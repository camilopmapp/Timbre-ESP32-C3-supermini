#include "arduino_secrets.h"

//TIMBRE ESP32 C3 SUPERMINI 6/04/2026

#include "top_secret.h"

#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>            // mDNS para timbre.local
#include <Update.h>             // OTA manual
#include "esp_idf_version.h"    // para detectar versiÃÂ³n de IDF
#include <WiFiClientSecure.h>   // HTTPS para Telegram
#include <UniversalTelegramBot.h> // Bot de Telegram

#define WDT_TIMEOUT 10
#define LED_RTC_INDICATOR 1

// Pines ESP32-C3 Super Mini


const int timbre1 = 2;
const int seleccionHorario = 4;

LiquidCrystal_I2C lcd(0x27, 16, 2);
RTC_DS3231 rtc;
WebServer server(80);
Preferences prefs;

const char* www_username = SECRET_WEB_USER;
const char* www_password = SECRET_WEB_PASSWORD;

bool isAuthenticated() {
  if (!server.authenticate(www_username, www_password)) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

const int HORARIO_A = 0;
const int HORARIO_B = 1;
const int HORARIO_C = 2;
const int HORARIO_D = 3;
const int HORARIO_E = 4;
const int HORARIO_F = 5;
const int HORARIO_OFF = 6;

int horarioActual = HORARIO_A;
unsigned long tiempoPulsado = 0;
unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 50;
const char* horarioLabels[] = {"A", "B", "C", "D", "E", "F", "OFF"};

struct Horario {
  char tipo;
  int hora;
  int minuto;
  byte diasSemana;
  int duracion;
};

Horario horarios[100];
int numHorarios = 0;
int duracionTimbreManual = 5;
int lastFiredMinute[100];  // minuto (hora*60+min) en que sonÃÂ³ cada entrada; -1 = nunca

const char* PREFS_NAMESPACE = "timbre";
const char* KEY_NUM_HORARIOS = "num_horarios";
const char* KEY_DURACION_MANUAL = "duracion_manual";
const char* KEY_HORARIOS = "horarios";
const char* KEY_HORARIO_ACTUAL = "horario_actual";
const char* KEY_SSID = "ssid";
const char* KEY_PASS = "pass";
const char* KEY_LAST_SYNC = "last_sync";
const char* KEY_TG_TOKEN = "tg_token";
const char* KEY_TG_CHAT  = "tg_chat";

// Telegram en RAM (se cargan de NVS o fallback a arduino_secrets.h)
char tgToken[64]  = "";
char tgChatId[24] = "";

WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", -18000, 60000);
bool apActive = false;
// Intervalo de reconexiÃ³n WiFi (usado por taskWiFiReconnect)
const unsigned long RECONNECT_INTERVAL = 30000;
unsigned long lastInternetCheck = 0;
const unsigned long INTERNET_CHECK_INTERVAL = 86400000;

// ====== Estado de Internet (cache) ======
volatile bool internetStatusCached = false;
volatile unsigned long lastInternetStatusUpdate = 0;
const unsigned long INTERNET_CACHE_INTERVAL = 30000;

// ---- Task no bloqueante para probar Internet (HTTP 204) con backoff ----
volatile bool internetCheckRequested = false;
volatile uint32_t internetProbeIntervalMs = 30000; // 30 s cuando hay Internet
static const uint32_t INTERNET_INTERVAL_OK = 30000;
static const uint32_t INTERNET_INTERVAL_BAD_MIN = 120000; // 2 min
static const uint32_t INTERNET_INTERVAL_BAD_MAX = 300000; // 5 min
TaskHandle_t hTaskInternet = NULL;

// ====== Telegram Bot ======
WiFiClientSecure telegramClient;
UniversalTelegramBot* botPtr = nullptr;

void initTelegramBot() {
  if (botPtr) { delete botPtr; botPtr = nullptr; }
  if (strlen(tgToken) >= 10) {
    botPtr = new UniversalTelegramBot(tgToken, telegramClient);
  }
}
volatile bool telegramRingRequested = false;
TaskHandle_t hTaskTelegram = NULL;
TaskHandle_t hTaskWiFiReconnect = NULL;

// ====== Candado de UI para asegurar banners visibles ======
volatile unsigned long uiLockUntilMs = 0;

// ====== Ventana segura NTP ======
const uint16_t NTP_SAFE_WINDOW_SEC = 120; // omitir NTP si faltan <120 s para el prÃÂ³ximo timbre

// ============================================
// Helper: retroiluminaciÃÂ³n segÃÂºn horario
// ============================================
void updateLcdFeedback() {
  if (horarioActual == HORARIO_OFF) {
    lcd.noBacklight();
  } else {
    lcd.backlight();
  }
}

void showBanner(const __FlashStringHelper* l1, const __FlashStringHelper* l2, uint16_t ms) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(l1);
  lcd.setCursor(0, 1);
  lcd.print(l2);
  uiLockUntilMs = millis() + ms;
  unsigned long start = millis();
  while (millis() - start < ms) {
    esp_task_wdt_reset();
    delay(100);
  }
  lcd.clear();
}

// Sobrecarga para cadenas normales (no flash)
void showBanner(const char* l1, const char* l2, uint16_t ms) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(l1);
  lcd.setCursor(0, 1);
  lcd.print(l2);
  uiLockUntilMs = millis() + ms;
  unsigned long start = millis();
  while (millis() - start < ms) {
    esp_task_wdt_reset();
    delay(100);
  }
  lcd.clear();
}

// ============================================
// FUNCIONES DE UTILIDAD
// ============================================

// Calcula segundos hasta el prÃÂ³ximo timbre de HOY para el horario activo (o -1 si no hay otro hoy)
long secondsToNextBellToday() {
  if (horarioActual == HORARIO_OFF || numHorarios == 0) return -1;
  DateTime now = rtc.now();
  long menorDiferencia = 24L * 60 * 60 + 1;  // sentinel
  byte bitIndex = (now.dayOfTheWeek() == 0) ? 6 : now.dayOfTheWeek() - 1;
  char tipoBuscado = horarioLabels[horarioActual][0];
  long segundosActual = now.hour() * 3600L + now.minute() * 60L + now.second();

  for (int i = 0; i < numHorarios; i++) {
    if (horarios[i].tipo == tipoBuscado && (horarios[i].diasSemana & (1 << bitIndex))) {
      long segundosHorario = horarios[i].hora * 3600L + horarios[i].minuto * 60L; // segundo 0
      long dif = segundosHorario - segundosActual;
      if (dif > 0 && dif < menorDiferencia) menorDiferencia = dif;
    }
  }
  return (menorDiferencia == 24L * 60 * 60 + 1) ? -1 : menorDiferencia;
}

// True si es seguro sincronizar NTP (no timbre en < windowSec y no estÃÂ¡ sonando)
bool safeToSyncNTPNow(uint16_t windowSec = NTP_SAFE_WINDOW_SEC) {
  if (digitalRead(timbre1) == HIGH) return false; // por si acaso
  long s = secondsToNextBellToday();
  if (s == -1) return true;      // no hay otro timbre hoy
  return s >= (long)windowSec;   // seguro si faltan >= ventana
}

// Reprograma el chequeo periÃÂ³dico para volver a intentar NTP pronto (p.ej., 125 s)
void scheduleNtpRetrySoon(uint16_t delaySec) {
  uint32_t delayMs = (uint32_t)delaySec * 1000UL;
  if (delayMs >= INTERNET_CHECK_INTERVAL) {
    delayMs = (INTERNET_CHECK_INTERVAL > 1000) ? INTERNET_CHECK_INTERVAL - 1000 : 1000;
  }
  if (delayMs < 1000) delayMs = 1000;
  lastInternetCheck = millis() - (INTERNET_CHECK_INTERVAL - delayMs);
}

void mostrarMensajeInternet() {
  showBanner(F("HORA DE INTERNET"), F("  SINCRONIZADA  "), 2000);
}

void updateInternetCache() {
  if (millis() - lastInternetStatusUpdate > INTERNET_CACHE_INTERVAL) {
    lastInternetStatusUpdate = millis();
    internetCheckRequested = true; // la tarea tInternet harÃÂ¡ el GET (no bloquea)
  }
}

bool hasInternetCached() {
  return internetStatusCached;
}

bool hasInternet() {
  return hasInternetCached();
}

void mostrarPantallaPrincipal(); // forward

void syncNTP() {
  if (WiFi.status() != WL_CONNECTED) return;

  Serial.println("Sincronizando con NTP...");
  unsigned long start = millis();
  bool updated = false;

  while (millis() - start < 3000) {
    esp_task_wdt_reset();
    if (timeClient.update()) {
      updated = true;
      break;
    }
    delay(100);
    esp_task_wdt_reset();
  }

  if (updated) {
    unsigned long epoch = timeClient.getEpochTime();
    rtc.adjust(DateTime(epoch));
    DateTime now = rtc.now();
    prefs.putULong(KEY_LAST_SYNC, now.unixtime());
    Serial.println("NTP OK: " + now.timestamp());
    mostrarMensajeInternet();
  } else {
    Serial.println("Error NTP");
    showBanner(F("ERROR NTP"), F("                "), 2000);
  }
  mostrarPantallaPrincipal();
}

void mostrarPantallaPrincipal() {
  // NOTA: en OFF, seguimos dibujando; la luz depende de updateLcdFeedback()
  if ((long)(millis() - uiLockUntilMs) < 0) return;

  DateTime now = rtc.now();
  String diaDeLaSemana;
  switch (now.dayOfTheWeek()) {
    case 0: diaDeLaSemana = F("Domingo"); break;
    case 1: diaDeLaSemana = F("Lunes"); break;
    case 2: diaDeLaSemana = F("Martes"); break;
    case 3: diaDeLaSemana = F("Miercoles"); break;
    case 4: diaDeLaSemana = F("Jueves"); break;
    case 5: diaDeLaSemana = F("Viernes"); break;
    case 6: diaDeLaSemana = F("Sabado"); break;
  }
  lcd.setCursor(0, 0);
  lcd.print(diaDeLaSemana);
  int espaciosNecesarios = 10 - diaDeLaSemana.length();
  for (int i = 0; i < espaciosNecesarios; i++) lcd.print(" ");
  String conectividad = "";
  if (WiFi.status() != WL_CONNECTED) {
    conectividad = "AP";
  } else if (hasInternetCached()) {
    conectividad = "W ";
  } else {
    conectividad = "w ";
  }
  String tipoHorario = (horarioActual == HORARIO_OFF) ? "-" : horarioLabels[horarioActual];
  lcd.print(F("H:"));
  lcd.print(tipoHorario);
  lcd.print(F("/"));
  lcd.print(conectividad);

  lcd.setCursor(0, 1);
  int proximaHora = -1, proximoMinuto = -1;
  long menorDiferencia = 24L * 60 * 60 + 1;
  byte bitIndex = (now.dayOfTheWeek() == 0) ? 6 : now.dayOfTheWeek() - 1;
  char tipoBuscado = horarioLabels[horarioActual][0];
  long segundosActual = now.hour() * 3600L + now.minute() * 60L + now.second();
  for (int i = 0; i < numHorarios; i++) {
    if (horarios[i].tipo == tipoBuscado && (horarios[i].diasSemana & (1 << bitIndex))) {
      long segundosHorario = horarios[i].hora * 3600L + horarios[i].minuto * 60L;
      long dif = segundosHorario - segundosActual;
      if (dif > 0 && dif < menorDiferencia) {
        menorDiferencia = dif;
        proximaHora = horarios[i].hora;
        proximoMinuto = horarios[i].minuto;
      }
    }
  }
  char linea[17];
  if (proximaHora != -1)
    snprintf(linea, sizeof(linea), "%02d:%02d:%02d>>>%02d:%02d", now.hour(), now.minute(), now.second(), proximaHora, proximoMinuto);
  else
    snprintf(linea, sizeof(linea), "%02d:%02d:%02d>>>--:--", now.hour(), now.minute(), now.second());
  lcd.print(linea);
}

void activarTimbre(int duracion, bool esManual = false) {
  digitalWrite(timbre1, HIGH);
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(F("     TIMBRE     "));
  lcd.setCursor(0, 1);
  if (esManual) lcd.print(F(" Timbre  Manual "));
  else          lcd.print(F("   AUTOMATICO   "));
  unsigned long inicioTimbre = millis();
  while (millis() - inicioTimbre < (unsigned long)duracion * 1000) {
    esp_task_wdt_reset();
    delay(100);
  }
  digitalWrite(timbre1, LOW);
  lcd.clear();
  mostrarPantallaPrincipal();
}

void loadHorariosFromPrefs() {
  numHorarios = prefs.getInt(KEY_NUM_HORARIOS, 0);
  if (numHorarios > 0) {
    size_t len = prefs.getBytes(KEY_HORARIOS, horarios, sizeof(Horario) * numHorarios);
    if (len != sizeof(Horario) * numHorarios) numHorarios = 0;
  }
}

void saveHorariosToPrefs() {
  prefs.putInt(KEY_NUM_HORARIOS, numHorarios);
  if (numHorarios > 0) {
    prefs.putBytes(KEY_HORARIOS, horarios, sizeof(Horario) * numHorarios);
  }
}

void loadDuracionManualFromPrefs() {
  duracionTimbreManual = prefs.getInt(KEY_DURACION_MANUAL, 5);
  if (duracionTimbreManual < 1 || duracionTimbreManual > 10) duracionTimbreManual = 5;
}

void saveDuracionManualToPrefs() {
  prefs.putInt(KEY_DURACION_MANUAL, duracionTimbreManual);
}

// ============================================
// API REST PARA EL EDITOR VISUAL
// ============================================

void handleGetSchedules() {
  if (!isAuthenticated()) return;

  String json = "[";
  for (int i = 0; i < numHorarios; i++) {
    if (i > 0) json += ",";
    json += "{";
    json += "\"id\":" + String(i) + ",";
    json += "\"type\":\"" + String(horarios[i].tipo) + "\",";
    json += "\"hour\":" + String(horarios[i].hora) + ",";
    json += "\"minute\":" + String(horarios[i].minuto) + ",";
    json += "\"days\":[";
    for (int j = 0; j < 7; j++) {
      if (j > 0) json += ",";
      json += String((horarios[i].diasSemana >> j) & 1);
    }
    json += "],";
    json += "\"duration\":" + String(horarios[i].duracion);
    json += "}";
  }
  json += "]";

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
}

// Guardar sin borrar otros tipos
void handleSaveSchedules() {
  if (!isAuthenticated()) return;

  if (!server.hasArg("horarios")) {
    server.send(400, "application/json", "{\"success\":false,\"message\":\"No se recibieron horarios\"}");
    return;
  }

  loadHorariosFromPrefs();
  String horariosStr = server.arg("horarios");

  char tipoForzado = 0;
  if (server.hasArg("tipo")) {
    String t = server.arg("tipo");
    if (t.length() == 1 && t[0] >= 'A' && t[0] <= 'F') tipoForzado = t[0];
  }

  bool tipoReemplazar[6] = {false,false,false,false,false,false};
  static Horario nuevos[100];   // static: evita ~1.3 KB en el stack
  int nNuevos = 0;

  int start = 0;
  while (start <= horariosStr.length()) {
    int nl = horariosStr.indexOf('\n', start);
    String line = (nl == -1) ? horariosStr.substring(start) : horariosStr.substring(start, nl);
    start = (nl == -1) ? horariosStr.length() + 1 : nl + 1;
    line.trim();
    if (line.length() == 0) continue;

    char tipo; int hora, minuto, duracion; char diasStr[8];
    if (sscanf(line.c_str(), "%c,%d,%d,%7s,%d", &tipo, &hora, &minuto, diasStr, &duracion) == 5) {
      if (tipo >= 'A' && tipo <= 'F' &&
          hora >= 0 && hora <= 23 &&
          minuto >= 0 && minuto <= 59 &&
          strlen(diasStr) == 7 &&
          duracion >= 1 && duracion <= 10) {

        byte dias = 0;
        for (int i = 0; i < 7; i++) if (diasStr[i] == '1') dias |= (1 << i);

        if (nNuevos < 100) {
          nuevos[nNuevos++] = {tipo, hora, minuto, dias, duracion};
          tipoReemplazar[tipo - 'A'] = true;
        }
      }
    }
  }

  if (tipoForzado) tipoReemplazar[tipoForzado - 'A'] = true;

  static Horario resultado[100]; // static: evita ~1.3 KB en el stack
  int nRes = 0;

  for (int i = 0; i < numHorarios && nRes < 100; i++) {
    char t = horarios[i].tipo;
    if (t >= 'A' && t <= 'F') {
      if (!tipoReemplazar[t - 'A']) {
        resultado[nRes++] = horarios[i];
      }
    }
  }
  for (int i = 0; i < nNuevos && nRes < 100; i++) {
    resultado[nRes++] = nuevos[i];
  }

  memcpy(horarios, resultado, sizeof(Horario) * nRes);
  numHorarios = nRes;
  saveHorariosToPrefs();

  showBanner(F("HORARIO GUARDADO"), F(" CORRECTAMENTE! "), 1500);
  mostrarPantallaPrincipal();

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"success\":true,\"message\":\"Horarios guardados\"}");
}

// --- Tarea Internet no bloqueante ---
void taskInternetProbe(void* parameter) {
  HTTPClient http;
  for (;;) {
    bool doCheck = false;
    if (internetCheckRequested) { doCheck = true; internetCheckRequested = false; }
    else if (millis() - lastInternetStatusUpdate >= internetProbeIntervalMs) { doCheck = true; }

    if (doCheck) {
      if (WiFi.status() == WL_CONNECTED) {
        http.setTimeout(900);
        http.begin("http://clients3.google.com/generate_204");
        int httpCode = http.GET();
        http.end();

        bool ok = (httpCode > 0 && httpCode < 400);
        internetStatusCached = ok;
        lastInternetStatusUpdate = millis();
        Serial.print("Internet cache (task): ");
        Serial.println(ok ? "SI" : "NO");

        if (ok) {
          internetProbeIntervalMs = INTERNET_INTERVAL_OK;
        } else {
          if (internetProbeIntervalMs < INTERNET_INTERVAL_BAD_MIN) internetProbeIntervalMs = INTERNET_INTERVAL_BAD_MIN;
          else if (internetProbeIntervalMs < INTERNET_INTERVAL_BAD_MAX) internetProbeIntervalMs += 60000;
          if (internetProbeIntervalMs > INTERNET_INTERVAL_BAD_MAX) internetProbeIntervalMs = INTERNET_INTERVAL_BAD_MAX;
        }
      } else {
        internetStatusCached = false;
        lastInternetStatusUpdate = millis();
        if (internetProbeIntervalMs < INTERNET_INTERVAL_BAD_MIN) internetProbeIntervalMs = INTERNET_INTERVAL_BAD_MIN;
      }
    }

    vTaskDelay(200 / portTICK_PERIOD_MS);
    taskYIELD();
  }
}

// ============================================
// TAREA TELEGRAM (no bloqueante)
// ============================================

void taskTelegram(void* parameter) {
  for (;;) {
    vTaskDelay(3000 / portTICK_PERIOD_MS);

    if (WiFi.status() != WL_CONNECTED) continue;
    if (strlen(tgToken) < 10) continue;  // token vacÃÂ­o: saltar

    if (!botPtr) continue;
    int n = botPtr->getUpdates(botPtr->last_message_received + 1);
    for (int i = 0; i < n; i++) {
      String chat_id = botPtr->messages[i].chat_id;

      // Solo responde al chat autorizado
      if (chat_id != String(tgChatId)) {
        botPtr->sendMessage(chat_id, "No autorizado.", "");
        continue;
      }

      String txt = botPtr->messages[i].text;
      txt.trim();

      if (txt == "/estado" || txt == "/start") {
        DateTime now = rtc.now();
        long s = secondsToNextBellToday();
        char nextStr[12];
        if (s > 0) snprintf(nextStr, sizeof(nextStr), "%ldm %lds", s / 60, s % 60);
        else        snprintf(nextStr, sizeof(nextStr), "ninguno hoy");
        char buf[200];
        snprintf(buf, sizeof(buf),
          "Timbre ESP32\n"
          "Hora: %02d:%02d:%02d\n"
          "Horario activo: %s\n"
          "WiFi IP: %s\n"
          "Internet: %s\n"
          "Proximo timbre: %s",
          now.hour(), now.minute(), now.second(),
          horarioLabels[horarioActual],
          WiFi.localIP().toString().c_str(),
          hasInternetCached() ? "Si" : "No",
          nextStr
        );
        botPtr->sendMessage(chat_id, buf, "");

      } else if (txt == "/sonar") {
        telegramRingRequested = true;
        botPtr->sendMessage(chat_id, "Timbre activado.", "");

      } else if (txt.startsWith("/horario")) {
        String tipo = txt.substring(8);
        tipo.trim();
        tipo.toUpperCase();
        int nuevo = -1;
        if      (tipo == "A")   nuevo = HORARIO_A;
        else if (tipo == "B")   nuevo = HORARIO_B;
        else if (tipo == "C")   nuevo = HORARIO_C;
        else if (tipo == "D")   nuevo = HORARIO_D;
        else if (tipo == "E")   nuevo = HORARIO_E;
        else if (tipo == "F")   nuevo = HORARIO_F;
        else if (tipo == "OFF") nuevo = HORARIO_OFF;

        if (nuevo == -1) {
          botPtr->sendMessage(chat_id, "Uso: /horario A   (opciones: A B C D E F OFF)", "");
        } else {
          horarioActual = nuevo;
          prefs.putInt(KEY_HORARIO_ACTUAL, horarioActual);
          String resp = "Horario cambiado a: ";
          resp += horarioLabels[horarioActual];
          botPtr->sendMessage(chat_id, resp, "");
        }

      } else if (txt == "/info") {
        if (horarioActual == HORARIO_OFF) {
          botPtr->sendMessage(chat_id, "Horario OFF. Sin timbres activos.", "");
          continue;
        }
        char tipoBuscado = horarioLabels[horarioActual][0];
        String resp = "Horario ";
        resp += tipoBuscado;
        resp += ":\n";
        int cnt = 0;
        for (int j = 0; j < numHorarios; j++) {
          if (horarios[j].tipo == tipoBuscado) {
            char line[20];
            snprintf(line, sizeof(line), "%02d:%02d (%ds)\n",
              horarios[j].hora, horarios[j].minuto, horarios[j].duracion);
            resp += line;
            cnt++;
          }
        }
        if (!cnt) resp += "Sin timbres programados.";
        botPtr->sendMessage(chat_id, resp, "");

      } else {
        botPtr->sendMessage(chat_id,
          "Comandos disponibles:\n"
          "/estado - Hora, horario, WiFi\n"
          "/sonar - Activar timbre manual\n"
          "/horario X - Cambiar horario (A-F u OFF)\n"
          "/info - Timbres del horario activo", "");
      }
    }
  }
}

// ============================================
// TAREA RECONEXIÃN WiFi (no bloquea loop)
// ============================================

void taskWiFiReconnect(void* param) {
  for (;;) {
    // Espera 30 s antes de cada intento (no bloqueante para loop)
    vTaskDelay(RECONNECT_INTERVAL / portTICK_PERIOD_MS);

    if (WiFi.status() == WL_CONNECTED) continue;  // ya conectado, nada que hacer

    String savedSSID = prefs.getString(KEY_SSID, "");
    String savedPASS = prefs.getString(KEY_PASS, "");
    if (savedSSID.length() == 0 || savedPASS.length() == 0) continue;

    Serial.println("Intentando reconexiÃ³n automÃ¡tica (tarea WiFi)...");
    WiFi.disconnect(false);
    vTaskDelay(500 / portTICK_PERIOD_MS);
    WiFi.begin(savedSSID.c_str(), savedPASS.c_str());

    bool reconnected = false;
    for (int i = 0; i < 30; i++) {          // 30 Ã 100 ms = 3 s mÃ¡ximo
      vTaskDelay(100 / portTICK_PERIOD_MS);
      if (WiFi.status() == WL_CONNECTED) { reconnected = true; break; }
    }

    if (reconnected) {
      Serial.println("WiFi reconectado desde tarea.");
      timeClient.begin();
      if (hasInternetCached()) {
        if (safeToSyncNTPNow()) {
          syncNTP();
        } else {
          Serial.println("NTP pospuesto (ventana segura tras reconexiÃ³n).");
          scheduleNtpRetrySoon(NTP_SAFE_WINDOW_SEC + 5);
        }
      }
      showBanner(F("WiFi RECONECTADO!"), F("                "), 2000);
      mostrarPantallaPrincipal();
    } else {
      // Fallo silencioso: el LCD ya muestra "AP" como indicador suficiente
      Serial.println("ReconexiÃ³n fallida. Reintento en 30 s.");
    }
  }
}

// ============================================
// SETUP Y LOOP
// ============================================

void setupWebServer(); // forward

void setup() {
  pinMode(LED_RTC_INDICATOR, OUTPUT);
  digitalWrite(LED_RTC_INDICATOR, HIGH);

  pinMode(seleccionHorario, INPUT);        // pull-down externo: reposo=LOW, pulsado=HIGH
  pinMode(timbre1, OUTPUT);
  digitalWrite(timbre1, LOW);

  Serial.begin(115200);

  // --- Watchdog compatible ESP-IDF 4 (core 2.x) y 5 (core 3.x) ---
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_deinit();   // en IDF5 existe

  esp_task_wdt_config_t wdt_config = {
    .timeout_ms     = WDT_TIMEOUT * 1000,  // segundos Ã¢ÂÂ ms
    .idle_core_mask = 1,                   // core 0 (ÃÂºnico del ESP32-C3)
    .trigger_panic  = true
  };

  esp_task_wdt_init(&wdt_config);
#else
  // IDF4 (core 2.x): firma antigua
  esp_task_wdt_init(WDT_TIMEOUT, true);
#endif
  esp_task_wdt_add(NULL);   // vigilar la tarea actual (loopTask)
  esp_task_wdt_reset();
  // ---------------------------------------------------------------

  // I2C adaptado al ESP32-C3 Super Mini (SDA/SCL en D4/D5 = GPIO6/7)
  Wire.begin(8, 9);  // SDA=GPIO8, SCL=GPIO9 (ESP32-C3 Super Mini)

  if (!rtc.begin()) {
    Serial.println("Error: No se encontrÃÂ³ RTC");
    showBanner(F("ERROR RTC"), F(" Reiniciando... "), 2000);
    ESP.restart();
  }

  rtc.writeSqwPinMode(DS3231_OFF);

  if (rtc.lostPower()) {
    Serial.println("RTC sin energÃÂ­a - ajustando fecha base");
    rtc.adjust(DateTime(2025, 1, 1, 0, 0, 0));
    showBanner(F("SIN PILA RTC"), F("SINCRONICE HORA"), 3000);
  }

  lcd.init();
  lcd.backlight();
  showBanner(F(" TIMBRE DIGITAL "), F("   AUTOMATICO   "), 2000);

  memset(lastFiredMinute, -1, sizeof(lastFiredMinute));

  prefs.begin(PREFS_NAMESPACE);
  loadHorariosFromPrefs();
  loadDuracionManualFromPrefs();
  horarioActual = prefs.getInt(KEY_HORARIO_ACTUAL, 0);

  // Cargar credenciales Telegram (NVS tiene prioridad sobre arduino_secrets.h)
  String nvsTgToken = prefs.getString(KEY_TG_TOKEN, "");
  String nvsTgChat  = prefs.getString(KEY_TG_CHAT,  "");
  if (nvsTgToken.length() > 0) nvsTgToken.toCharArray(tgToken, sizeof(tgToken));
  else strncpy(tgToken, SECRET_BOT_TOKEN, sizeof(tgToken)-1);
  if (nvsTgChat.length() > 0) nvsTgChat.toCharArray(tgChatId, sizeof(tgChatId));
  else strncpy(tgChatId, SECRET_CHAT_ID, sizeof(tgChatId)-1);
  updateLcdFeedback();  // adapta la luz segÃÂºn el horario guardado

  String savedSSID = prefs.getString(KEY_SSID, "");
  String savedPASS = prefs.getString(KEY_PASS, "");

  if (savedSSID != "") {
    WiFi.begin(savedSSID.c_str(), savedPASS.c_str());
  }

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
    esp_task_wdt_reset();
  }

  Serial.println("Activando AP TimbreConfigAP (siempre activo)...");
  WiFi.softAP("TimbreConfigAP", SECRET_AP_PASSWORD, 1, 0, 5, WIFI_AUTH_WPA2_PSK);
  apActive = true;

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi tambiÃÂ©n conectado! IP: " + WiFi.localIP().toString());
    lcd.setCursor(0, 0);
    lcd.print(F("WiFi + AP ACTIVO"));
    lcd.setCursor(0, 1);
    lcd.print(WiFi.localIP());

    for (int i = 4; i > 0; i--) {
      lcd.setCursor(15, 1);
      lcd.print(i);
      unsigned long start2 = millis();
      while (millis() - start2 < 1000) { esp_task_wdt_reset(); delay(100); }
    }

    HTTPClient tempHttp;
    tempHttp.setTimeout(2000);
    tempHttp.begin("http://clients3.google.com/generate_204");
    int tempHttpCode = tempHttp.GET();
    tempHttp.end();
    esp_task_wdt_reset();

    bool internetAvailable = (tempHttpCode > 0 && tempHttpCode < 400);
    internetStatusCached = internetAvailable;
    lastInternetStatusUpdate = millis();

    if (internetAvailable) {
      Serial.println("Internet detectado - sincronizando NTP...");
      timeClient.begin();
      if (safeToSyncNTPNow()) {
        syncNTP();
      } else {
        Serial.println("NTP pospuesto (ventana segura activa en arranque).");
        scheduleNtpRetrySoon(NTP_SAFE_WINDOW_SEC + 5);
      }
    } else {
      Serial.println("WiFi OK, sin internet - NTP omitido");
      timeClient.begin();
      DateTime now = rtc.now();
      prefs.putULong(KEY_LAST_SYNC, now.unixtime());
    }
  } else {
    showBanner(F("Solo AP ACTIVO"), F("192.168.4.1"), 2000);
    internetStatusCached = false;
    lastInternetStatusUpdate = millis();
  }

  mostrarPantallaPrincipal();

  setupWebServer();

  // mDNS: permite usar http://timbre.local
  if (!MDNS.begin("timbre")) {
    Serial.println("Error iniciando mDNS");
  } else {
    Serial.println("mDNS iniciado: http://timbre.local");
  }

  xTaskCreate(taskInternetProbe, "tInternet", 4096, NULL, 1, &hTaskInternet);
  xTaskCreate(taskWiFiReconnect, "tWiFiRecon", 4096, NULL, 1, &hTaskWiFiReconnect);

  // Telegram Bot
  telegramClient.setInsecure();
  initTelegramBot();
  xTaskCreate(taskTelegram, "tTelegram", 8192, NULL, 1, &hTaskTelegram);
  Serial.println("Telegram bot iniciado.");
}

void loop() {
  esp_task_wdt_reset();
  delay(1);  // pequeÃÂ±a pausa

  server.handleClient();

  // Timbre solicitado por Telegram
  if (telegramRingRequested) {
    telegramRingRequested = false;
    activarTimbre(duracionTimbreManual, true);
  }

  if (WiFi.status() == WL_CONNECTED) {
    updateInternetCache();
  }

  DateTime now = rtc.now();

  static int ultimoSegundo = -1;
  if ((long)(millis() - uiLockUntilMs) >= 0 && now.second() != ultimoSegundo) {
    ultimoSegundo = now.second();
    mostrarPantallaPrincipal();
  }

  if (WiFi.status() != WL_CONNECTED && !apActive) {
    WiFi.softAP("TimbreConfigAP", SECRET_AP_PASSWORD, 1, 0, 5, WIFI_AUTH_WPA2_PSK);
    apActive = true;
    showBanner(F("AP:TimbreConfigAP"), F("192.168.4.1"), 2000);
    mostrarPantallaPrincipal();
  }
  else if (WiFi.status() == WL_CONNECTED && !apActive) {
    WiFi.softAP("TimbreConfigAP", SECRET_AP_PASSWORD, 1, 0, 5, WIFI_AUTH_WPA2_PSK);
    apActive = true;
    timeClient.begin();
    showBanner(F("WiFi + AP ACTIVO"), F("                "), 2000);
    mostrarPantallaPrincipal();
  }

  // La reconexion WiFi corre en taskWiFiReconnect (no bloquea loop)

  if (WiFi.status() == WL_CONNECTED && (millis() - lastInternetCheck > INTERNET_CHECK_INTERVAL)) {
    lastInternetCheck = millis();
    bool timbreSonando = digitalRead(timbre1) == HIGH;
    if (!timbreSonando && hasInternetCached()) {
      if (safeToSyncNTPNow()) {
        Serial.println("Internet detectado (cache) - sincronizando (ventana segura OK)...");
        syncNTP();
      } else {
        Serial.println("NTP pospuesto por ventana segura (<120s al prÃÂ³ximo timbre).");
        scheduleNtpRetrySoon(NTP_SAFE_WINDOW_SEC + 5);
      }
    }
  }

  int reading = digitalRead(seleccionHorario);
  static int lastReading = LOW;   // pull-down externo: reposo = LOW
  if (reading != lastReading) lastDebounceTime = millis();

  if ((millis() - lastDebounceTime) > debounceDelay) {
    if (reading == HIGH) {  // pull-down externo: HIGH = botÃÂ³n presionado
      if (tiempoPulsado == 0) {
        tiempoPulsado = millis();
      } else if (millis() - tiempoPulsado >= 3000) {
        digitalWrite(timbre1, HIGH);
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print(F(" Timbre  Manual "));
        lcd.setCursor(0, 1);
        lcd.print(F("                "));
        unsigned long inicioTimbre = millis();
        while (millis() - inicioTimbre < (unsigned long)duracionTimbreManual * 1000) {
          esp_task_wdt_reset();
          delay(100);
        }
        digitalWrite(timbre1, LOW);
        lcd.clear();
        mostrarPantallaPrincipal();
        tiempoPulsado = 0;
      }
    } else if (tiempoPulsado != 0) {
      horarioActual = (horarioActual + 1) % 7;
      prefs.putInt(KEY_HORARIO_ACTUAL, horarioActual);
      updateLcdFeedback();
      tiempoPulsado = 0;
      mostrarPantallaPrincipal();
    }
  }
  lastReading = reading;

  if (horarioActual != HORARIO_OFF) {
    byte diaActual = now.dayOfTheWeek();
    char tipoHorario = horarioLabels[horarioActual][0];
    byte bitIndex = (diaActual == 0) ? 6 : diaActual - 1;
    int minActual = now.hour() * 60 + now.minute();
    for (int i = 0; i < numHorarios; i++) {
      if (horarios[i].tipo == tipoHorario &&
          now.hour() == horarios[i].hora &&
          now.minute() == horarios[i].minuto &&
          now.second() < 5 &&                      // ventana 5 s: tolera bloqueos breves
          lastFiredMinute[i] != minActual &&        // no disparar dos veces en el mismo minuto
          (horarios[i].diasSemana & (1 << bitIndex))) {
        lastFiredMinute[i] = minActual;
        activarTimbre(horarios[i].duracion);
      }
    }
  }
}

// ============================================
// CONFIGURACIÃÂN DEL SERVIDOR WEB
// ============================================

void setupWebServer() {
  // PÃÂ¡gina principal
  server.on("/", []() {
    if (!isAuthenticated()) return;

    String html = F("<!DOCTYPE html><html><head><title>&#128276; Timbre ESP32-C3</title>");
    html += F("<meta name='viewport' content='width=device-width, initial-scale=1.0'>");
    html += F("<meta charset='UTF-8'>");
    html += F("<style>");
    html += F("* {margin:0;padding:0;box-sizing:border-box;}");
    html += F("body{font-family:'Segoe UI',Arial,sans-serif;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);min-height:100vh;padding:20px;}");
    html += F(".container{max-width:1200px;margin:0 auto;}");
    html += F(".header{text-align:center;color:white;margin-bottom:30px;padding:20px;}");
    html += F(".header h1{font-size:2.5em;margin-bottom:10px;text-shadow:2px 2px 4px rgba(0,0,0,0.3);}");
    html += F(".header .subtitle{font-size:1.2em;opacity:0.9;}");
    html += F(".dashboard{display:grid;grid-template-columns:repeat(auto-fit,minmax(350px,1fr));gap:20px;margin-bottom:30px;}");
    html += F(".card{background:rgba(255,255,255,0.95);border-radius:20px;padding:25px;backdrop-filter:blur(10px);box-shadow:0 20px 40px rgba(0,0,0,0.1);}");
    html += F(".card-header{display:flex;align-items:center;margin-bottom:20px;padding-bottom:15px;border-bottom:2px solid #f0f0f0;}");
    html += F(".card-icon{font-size:2em;margin-right:15px;}");
    html += F(".card-title{font-size:1.4em;font-weight:600;color:#2d3748;}");
    html += F(".status-grid{display:grid;grid-template-columns:1fr 1fr;gap:15px;margin-bottom:20px;}");
    html += F(".status-item{background:#f8f9fa;padding:15px;border-radius:12px;text-align:center;}");
    html += F(".status-label{font-size:0.9em;color:#718096;margin-bottom:5px;}");
    html += F(".status-value{font-size:1.3em;font-weight:600;color:#2d3748;}");
    html += F(".status-value.online{color:#48bb78;}");
    html += F(".btn-group{display:flex;gap:10px;flex-wrap:wrap;}");
    html += F(".btn{flex:1;min-width:120px;padding:12px 20px;border:none;border-radius:12px;font-size:0.9em;font-weight:600;cursor:pointer;transition:all 0.3s ease;text-decoration:none;text-align:center;}");
    html += F(".btn-primary{background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);color:white;}");
    html += F(".btn-secondary{background:linear-gradient(135deg,#48bb78 0%,#38a169 100%);color:white;}");
    html += F(".btn-warning{background:linear-gradient(135deg,#ed8936 0%,#dd6b20 100%);color:white;}");
    html += F(".btn-danger{background:linear-gradient(135deg,#f56565 0%,#e53e3e 100%);color:white;}");
    html += F(".btn:hover{transform:translateY(-2px);box-shadow:0 10px 25px rgba(102,126,234,0.3);}");
    html += F(".hidden{display:none;}");
    html += F("iframe{border:none;border-radius:12px;}");
    html += F(".duration-slider{width:100%;height:8px;border-radius:4px;background:#e2e8f0;-webkit-appearance:none;appearance:none;}");
    html += F(".duration-slider::-webkit-slider-thumb{-webkit-appearance:none;appearance:none;width:20px;height:20px;border-radius:50%;background:#667eea;cursor:pointer;}");
    html += F(".duration-value{text-align:center;font-size:1.1em;font-weight:bold;color:#667eea;margin-top:8px;}");
    html += F("#wifi-rssi{transition: color .2s;}.rssi-good{color:#38a169;}.rssi-ok{color:#d69e2e;}.rssi-weak{color:#dd6b20;}.rssi-bad{color:#e53e3e;}");
    html += F("@media (max-width: 768px){.dashboard{grid-template-columns:1fr;}.header h1{font-size:2em;}}");
    html += F("</style>");
    html += F("</head><body>");

    // HEADER
    html += F("<div class='container'>");
    html += F("<div class='header'>");
    html += F("<h1>&#128276; Timbre Autom&aacute;tico para Colegios</h1>");
    html += F("<div class='subtitle'>Control inteligente de horarios escolares</div>");
    html += F("</div>");

    html += F("<div class='dashboard'>");

    // TARJETA ESTADO DEL SISTEMA
    html += F("<div class='card'>");
    html += F("<div class='card-header'>");
    html += F("<div class='card-icon'>&#128202;</div>");
    html += F("<div class='card-title'>Estado del Timbre</div>");
    html += F("</div>");
    html += F("<div class='status-grid'>");

    // Conectividad (en vivo)
    html += F("<div class='status-item'>");
    html += F("<div class='status-label'>&#127760; Conectividad</div>");
    html += F("<div class='status-value online'><span id='conectividad-icon'>&#128993;</span> <span id='conectividad-text'>AP (Sin WiFi)</span></div>");
    html += F("</div>");

    // Horario activo (en vivo)
    html += F("<div class='status-item'>");
    html += F("<div class='status-label'>&#9200; Horario Activo</div>");
    html += F("<div class='status-value'><span id='horario-activo'>-</span></div>");
    html += F("</div>");

    // SeÃÂ±al WiFi (en vivo)
    html += F("<div class='status-item'>");
    html += F("<div class='status-label'>&#128225; Se&ntilde;al WiFi</div>");
    html += F("<div class='status-value online'><span id='wifi-icon'>&#128225;</span> <span id='wifi-text'>Sin se&ntilde;al</span></div>");
    html += F("<div class='status-label' id='wifi-rssi' style='margin-top:6px;font-size:0.85em;color:#718096;'>(- dBm)</div>");
    html += F("</div>");

    // PrÃÂ³ximo timbre (en vivo)
    html += F("<div class='status-item'>");
    html += F("<div class='status-label'>&#128276; Pr&oacute;ximo Timbre</div>");
    html += F("<div class='status-value' id='proximo-timbre'>--:--</div>");
    html += F("</div>");

    html += F("</div>");
    html += F("</div>");

    // TARJETA CONTROL MANUAL
    html += F("<div class='card'>");
    html += F("<div class='card-header'>");
    html += F("<div class='card-icon'>&#128276;</div>");
    html += F("<div class='card-title'>Control Manual</div>");
    html += F("</div>");
    html += F("<p style='margin-bottom:20px;color:#718096;'>Activa el timbre manualmente con confirmaci&oacute;n de seguridad</p>");
    html += F("<div class='btn-group'>");
    html += F("<button id='timbreBtn' class='btn btn-warning'>&#128276; Activar Timbre</button>");
    html += F("<button id='confirmBtn' class='btn btn-danger hidden'>&#9989; Confirmar</button>");
    html += F("<button id='cancelBtn' class='btn btn-secondary hidden'>&#10060; Cancelar</button>");
    html += F("</div>");
    // DuraciÃÂ³n manual
    html += F("<div style='margin-top:18px;background:#f8f9fa;padding:15px;border-radius:12px;'>");
    html += F("<label style='display:block;margin-bottom:8px;font-weight:600;color:#4a5568;'>&#9201; Duraci&oacute;n del timbre manual</label>");
    html += F("<input type='range' id='durManual' min='1' max='10' value='");
    html += String(duracionTimbreManual);
    html += F("' oninput='document.getElementById(\"durVal\").textContent=this.value+\" s\"' class='duration-slider'>");
    html += F("<div class='duration-value'><span id='durVal'>");
    html += String(duracionTimbreManual);
    html += F(" s</span></div>");
    html += F("<div class='btn-group' style='margin-top:10px;'>");
    html += F("<button class='btn btn-primary' onclick='fetch(\"/set_manual_duration?sec=\"+document.getElementById(\"durManual\").value).then(_=>alert(\"Duraci&oacute;n guardada\"))'>&#128190; Guardar duraci&oacute;n</button>");
    html += F("</div>");
    html += F("</div>");
    html += F("</div>");

    // TARJETA CONFIGURACIÃÂN
    html += F("<div class='card'>");
    html += F("<div class='card-header'>");
    html += F("<div class='card-icon'>&#9881;</div>");
    html += F("<div class='card-title'>Configuraci&oacute;n</div>");
    html += F("</div>");

    // Grid 2x2 de botones simÃÂ©tricos
    html += F("<div style='display:grid;grid-template-columns:1fr 1fr;gap:12px;margin-bottom:20px;'>");

    // BotÃÂ³n 1: WiFi
    if (WiFi.status() != WL_CONNECTED) {
      html += F("<a href='/wifi_config' class='btn btn-primary' style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:18px 10px;text-align:center;min-height:80px;'>");
      html += F("<span style='font-size:1.6em;'>&#128246;</span><span>Configurar WiFi</span></a>");
    } else {
      html += F("<a href='/wifi_reconfig' class='btn btn-primary' style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:18px 10px;text-align:center;min-height:80px;'>");
      html += F("<span style='font-size:1.6em;'>&#128260;</span><span>Cambiar WiFi</span></a>");
    }

    // BotÃÂ³n 2: Sincronizar Hora
    html += F("<button onclick='setTime()' class='btn btn-secondary' style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:18px 10px;text-align:center;min-height:80px;'>");
    html += F("<span style='font-size:1.6em;'>&#128336;</span><span>Sincronizar Hora</span></button>");

    // BotÃÂ³n 3: Actualizar Firmware
    html += F("<a href='/update' class='btn btn-secondary' style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:18px 10px;text-align:center;min-height:80px;'>");
    html += F("<span style='font-size:1.6em;'>&#11014;</span><span>Actualizar Firmware</span></a>");

    // BotÃÂ³n 4: Telegram Ã¢ÂÂ badge activo/inactivo
    html += F("<a href='/telegram_config' style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:18px 10px;text-align:center;min-height:80px;text-decoration:none;border-radius:12px;font-size:0.9em;font-weight:600;transition:all 0.3s ease;");
    if (strlen(tgToken) > 9 && strlen(tgChatId) > 0) {
      html += F("background:linear-gradient(135deg,#48bb78 0%,#38a169 100%);color:white;'>");
      html += F("<span style='font-size:1.6em;'>&#9992;</span><span>Telegram Bot</span>");
      html += F("<span style='font-size:0.72em;background:rgba(255,255,255,0.25);padding:2px 8px;border-radius:20px;margin-top:2px;'>&#9679; Activo</span>");
    } else {
      html += F("background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);color:white;'>");
      html += F("<span style='font-size:1.6em;'>&#9992;</span><span>Telegram Bot</span>");
      html += F("<span style='font-size:0.72em;background:rgba(255,255,255,0.2);padding:2px 8px;border-radius:20px;margin-top:2px;'>Sin configurar</span>");
    }
    html += F("</a>");

    html += F("</div>");

    // Selector de horario
    html += F("<div style='margin-top:4px;'>");
    html += F("<label style='display:block;margin-bottom:8px;color:#4a5568;font-weight:600;'>&#128197; Cambiar Horario</label>");
    html += F("<select id='selHorario' onchange=\"location.href='/change_horario?h='+this.value;\" style='width:100%;padding:12px;border:2px solid #e2e8f0;border-radius:12px;background:white;'>");
    for (int i = 0; i < 7; i++) {
      html += F("<option value='");
      html += String(i);
      html += F("' ");
      if (i == horarioActual) html += F("selected");
      html += F(">");
      html += horarioLabels[i];
      html += F("</option>");
    }
    html += F("</select>");
    html += F("</div>");

    html += F("</div>");
    html += F("</div>");

    html += F("</div>");

    // EDITOR VISUAL DE HORARIOS (IFRAME)
    html += F("<div class='card' style='grid-column: 1 / -1;'>");
    html += F("<div class='card-header'>");
    html += F("<div class='card-icon'>&#9200;</div>");
    html += F("<div class='card-title'>Programaci&oacute;n de Horarios - Editor Visual</div>");
    html += F("</div>");
    html += F("<iframe id='editorFrame' src='/schedule_editor' style='width:100%;height:800px;'></iframe>");
    html += F("</div>");

    // FOOTER
    html += F("<div style='text-align:center;color:white;opacity:0.8;margin-top:30px;padding:20px;'>");
    html += F("<p>&#128276; Sistema de Timbre Autom&aacute;tico</p>");
    html += F("<p>Soporte T&eacute;cnico: <a href='https://wa.me/3183943339' style='color:#90cdf4;text-decoration:none;'>&#128241; WhatsApp 3183943339</a></p>");
    html += F("</div>");
    html += F("</div>");

    // SCRIPTS
    html += F("<script>");
    html += F("function setTime(){let d=new Date();fetch('/set_time?year='+d.getFullYear()+'&month='+(d.getMonth()+1)+'&day='+d.getDate()+'&hour='+d.getHours()+'&minute='+d.getMinutes()+'&second='+d.getSeconds());alert('&#128336; Hora enviada al dispositivo');}");

    // Polling en tiempo real
    html += F("let lastHorario=null;const horarioMap=['A','B','C','D','E','F','OFF'];");
    html += F("function pollStatus(){");
    html += F(" fetch('/get_status_full').then(r=>r.json()).then(s=>{");
    html += F("  const ci=document.getElementById('conectividad-icon'); if(ci) ci.innerHTML=s.conn_icon||'&#128308;';");
    html += F("  const ct=document.getElementById('conectividad-text'); if(ct) ct.textContent=s.conn_text||'Sin conexi&oacute;n';");
    html += F("  const lbl=document.getElementById('horario-activo'); if(lbl) lbl.textContent=s.label||'-';");
    html += F("  const sel=document.getElementById('selHorario'); if(sel && String(sel.value)!==String(s.horario)) sel.value=String(s.horario);");
    html += F("  const wi=document.getElementById('wifi-icon'); if(wi) wi.innerHTML=s.wifi_icon||'&#128225;';");
    html += F("  const wt=document.getElementById('wifi-text'); if(wt) wt.textContent=s.wifi_text||'Sin se&ntilde;al';");
    html += F("  const wr=document.getElementById('wifi-rssi'); if(wr){ let cls='rssi-bad';");
    html += F("    if(typeof s.rssi==='number' && s.rssi>-1000){ wr.textContent='('+s.rssi+' dBm)';");
    html += F("      if(s.rssi>-60) cls='rssi-good'; else if(s.rssi>-70) cls='rssi-ok'; else if(s.rssi>-80) cls='rssi-weak'; else cls='rssi-bad';");
    html += F("    } else { wr.textContent='(sin RSSI)'; cls='rssi-bad'; }");
    html += F("    wr.classList.remove('rssi-good','rssi-ok','rssi-weak','rssi-bad'); wr.classList.add(cls); }");
    html += F("  const pt=document.getElementById('proximo-timbre'); if(pt && s.next) pt.textContent=s.next;");
    html += F("  if(lastHorario===null) lastHorario=s.horario;");
    html += F("  if(lastHorario!==s.horario){ lastHorario=s.horario; const iframe=document.getElementById('editorFrame'); if(iframe&&iframe.contentWindow){ const tipo=(s.horario>=0&&s.horario<=5)?horarioMap[s.horario]:null; if(tipo) iframe.contentWindow.postMessage({type:'scheduleType',value:tipo},'*'); }}");
    html += F(" }).catch(()=>{});");
    html += F("}");
    html += F("document.addEventListener('DOMContentLoaded',function(){ pollStatus(); setInterval(pollStatus,1000); });");

    // Script timbre manual
    html += F("document.addEventListener('DOMContentLoaded',function(){");
    html += F(" const tb=document.getElementById('timbreBtn'); const cb=document.getElementById('confirmBtn'); const xb=document.getElementById('cancelBtn');");
    html += F(" tb.onclick=function(){ tb.classList.add('hidden'); cb.classList.remove('hidden'); xb.classList.remove('hidden'); setTimeout(()=>{tb.classList.remove('hidden'); cb.classList.add('hidden'); xb.classList.add('hidden');},5000); };");
    html += F(" cb.onclick=function(){ fetch('/manual_timbre'); alert('&#128276; Timbre activado correctamente!'); cb.classList.add('hidden'); xb.classList.add('hidden'); tb.classList.remove('hidden'); };");
    html += F(" xb.onclick=function(){ tb.classList.remove('hidden'); cb.classList.add('hidden'); xb.classList.add('hidden'); };");
    html += F("});");

    // Scripts Telegram
    html += F("function toggleTgEye(){var i=document.getElementById('tgToken');var b=event.target;i.type=(i.type==='password')?'text':'password';b.textContent=(i.type==='password')?'&#128065;':'&#128584;';}");
    html += F("function saveTelegram(){");
    html += F("var t=document.getElementById('tgToken').value.trim();");
    html += F("var c=document.getElementById('tgChat').value.trim();");
    html += F("if(!t||!c){showTgMsg('Completa el token y el Chat ID.','err');return;}");
    html += F("if(t.length<10){showTgMsg('El token no parece v&aacute;lido.','err');return;}");
    html += F("fetch('/save_telegram?token='+encodeURIComponent(t)+'&chat='+encodeURIComponent(c))");
    html += F(".then(r=>r.ok?showTgMsg('&#10003; Guardado. Reiniciando bot...','ok'):showTgMsg('Error al guardar.','err'))");
    html += F(".catch(()=>showTgMsg('Sin respuesta del dispositivo.','err'));}");
    html += F("function testTelegram(){");
    html += F("showTgMsg('Enviando mensaje de prueba...','info');");
    html += F("fetch('/test_telegram').then(r=>r.json()).then(d=>showTgMsg(d.ok?'&#10003; Mensaje enviado correctamente.':'&#10007; Fallo: '+d.msg,'ok'===d.ok?'ok':'err')).catch(()=>showTgMsg('Sin respuesta.','err'));}");
    html += F("function clearTelegram(){");
    html += F("if(!confirm('&#191;Borrar la configuraci&oacute;n de Telegram?'))return;");
    html += F("fetch('/clear_telegram').then(r=>r.ok?location.reload():showTgMsg('Error al borrar.','err'));}");
    html += F("function showTgMsg(m,t){var el=document.getElementById('tgMsg');el.innerHTML=m;");
    html += F("var styles={ok:'background:#c6f6d5;color:#276749;',err:'background:#fed7d7;color:#c53030;',info:'background:#bee3f8;color:#2a69ac;'};");
    html += F("el.style.cssText=(styles[t]||styles.info)+'display:block;padding:10px;border-radius:8px;font-size:.88em;font-weight:600;margin-top:10px;';");
    html += F("if(t!=='info')setTimeout(()=>el.style.display='none',4000);}");

    html += F("</script>");
    html += F("</body></html>");
    server.send(200, "text/html", html);
  });

  // ====== Estado completo para la web (AJAX) ======
  server.on("/get_status_full", HTTP_GET, []() {
    if (!isAuthenticated()) return;

    // Conectividad
    bool wifi = (WiFi.status() == WL_CONNECTED);
    bool inet = hasInternetCached();
    String conn_icon = "&#128308;";
    String conn_text = "Sin conexion";
    if (!wifi) { conn_icon = "&#128993;"; conn_text = "AP (Sin WiFi)"; }
    else if (inet) { conn_icon = "&#128994;"; conn_text = "WiFi + Internet"; }
    else { conn_icon = "&#128992;"; conn_text = "WiFi (Sin Internet)"; }

    // RSSI -> calidad
    long rssi = wifi ? WiFi.RSSI() : -1000;
    String wifi_icon = "&#128245;";
    String wifi_text = "Sin senal";
    if (wifi) {
      if (rssi > -50) { wifi_icon = "&#128246;&#128246;&#128246;"; wifi_text = "Excelente"; }
      else if (rssi > -65) { wifi_icon = "&#128246;&#128246;"; wifi_text = "Buena"; }
      else if (rssi > -75) { wifi_icon = "&#128246;"; wifi_text = "Regular"; }
      else { wifi_icon = "&#128245;"; wifi_text = "Debil"; }
    }

    // PrÃÂ³ximo timbre
    DateTime now = rtc.now();
    int proximaHora = -1, proximoMinuto = -1;
    long menorDiferencia = 24L * 60 * 60 + 1;
    byte bitIndex = (now.dayOfTheWeek() == 0) ? 6 : now.dayOfTheWeek() - 1;
    char tipoBuscado = horarioLabels[horarioActual][0];
    long segundosActual = now.hour() * 3600L + now.minute() * 60L + now.second();
    if (horarioActual != HORARIO_OFF) {
      for (int i = 0; i < numHorarios; i++) {
        if (horarios[i].tipo == tipoBuscado && (horarios[i].diasSemana & (1 << bitIndex))) {
          long segundosHorario = horarios[i].hora * 3600L + horarios[i].minuto * 60L;
          long dif = segundosHorario - segundosActual;
          if (dif > 0 && dif < menorDiferencia) {
            menorDiferencia = dif;
            proximaHora = horarios[i].hora;
            proximoMinuto = horarios[i].minuto;
          }
        }
      }
    }

    char next_str[6]; // "HH:MM"
    if (proximaHora != -1) snprintf(next_str, sizeof(next_str), "%02d:%02d", proximaHora, proximoMinuto);
    else snprintf(next_str, sizeof(next_str), "--:--");

    String label = (horarioActual == HORARIO_OFF) ? "-" : horarioLabels[horarioActual];

    char json[256];
    snprintf(json, sizeof(json),
      "{\"horario\":%d,\"label\":\"%s\",\"conn_icon\":\"%s\","
      "\"conn_text\":\"%s\",\"wifi_icon\":\"%s\","
      "\"wifi_text\":\"%s\",\"rssi\":%ld,\"next\":\"%s\"}",
      horarioActual, label.c_str(),
      conn_icon.c_str(), conn_text.c_str(),
      wifi_icon.c_str(), wifi_text.c_str(),
      rssi, next_str
    );
    server.send(200, "application/json", json);
  });

  // Ã¢ÂÂÃ¢ÂÂ Telegram config endpoints Ã¢ÂÂÃ¢ÂÂ
  server.on("/telegram_config", HTTP_GET, []() {
    if (!isAuthenticated()) return;

    String html = F("<!DOCTYPE html><html><head><title>Telegram Bot - Timbre</title><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>");
    html += F("<style>");
    html += F("*{box-sizing:border-box;margin:0;padding:0;}");
    html += F("body{font-family:Segoe UI,Arial,sans-serif;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}");
    html += F(".container{background:#fff;border-radius:20px;padding:35px;max-width:480px;width:100%;box-shadow:0 20px 40px rgba(0,0,0,0.15);}");
    html += F(".header{text-align:center;margin-bottom:28px;}");
    html += F(".icon{font-size:2.8em;margin-bottom:10px;}");
    html += F("h1{color:#2d3748;font-size:1.7em;margin-bottom:6px;}");
    html += F(".subtitle{color:#718096;font-size:.95em;}");
    html += F(".badge{display:inline-flex;align-items:center;gap:5px;font-size:.8em;font-weight:700;padding:4px 12px;border-radius:20px;margin-top:10px;}");
    html += F(".badge-ok{background:#c6f6d5;color:#276749;}.badge-off{background:#e2e8f0;color:#718096;}");
    html += F(".field{margin-bottom:18px;}");
    html += F(".field label{display:block;margin-bottom:7px;color:#4a5568;font-weight:600;font-size:.95em;}");
    html += F(".field .hint{font-size:.78em;color:#718096;margin-top:4px;}");
    html += F(".inp{width:100%;padding:12px 42px 12px 14px;border:2px solid #e2e8f0;border-radius:10px;font-size:1em;transition:border-color .2s;}");
    html += F(".inp:focus{outline:none;border-color:#667eea;box-shadow:0 0 0 3px rgba(102,126,234,.12);}");
    html += F(".inp-plain{width:100%;padding:12px 14px;border:2px solid #e2e8f0;border-radius:10px;font-size:1em;transition:border-color .2s;}");
    html += F(".inp-plain:focus{outline:none;border-color:#667eea;box-shadow:0 0 0 3px rgba(102,126,234,.12);}");
    html += F(".pass-wrap{position:relative;}");
    html += F(".eye-btn{position:absolute;right:12px;top:50%;transform:translateY(-50%);background:none;border:none;cursor:pointer;font-size:1.1em;color:#718096;}");
    html += F(".eye-btn:hover{color:#667eea;}");
    html += F(".saved-val{font-family:monospace;font-size:.82em;background:#f8f9fa;padding:2px 7px;border-radius:4px;color:#4a5568;}");
    html += F(".btn-grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:6px;}");
    html += F(".btn{padding:13px;border:none;border-radius:10px;font-size:.95em;font-weight:700;cursor:pointer;transition:all .2s;text-align:center;}");
    html += F(".btn-save{background:linear-gradient(135deg,#667eea,#764ba2);color:#fff;}");
    html += F(".btn-test{background:linear-gradient(135deg,#48bb78,#38a169);color:#fff;}");
    html += F(".btn-del{background:linear-gradient(135deg,#fc8181,#e53e3e);color:#fff;}");
    html += F(".btn-back{background:#e2e8f0;color:#4a5568;}");
    html += F(".btn:hover{transform:translateY(-2px);opacity:.9;}");
    html += F(".btn:disabled{opacity:.6;cursor:not-allowed;transform:none;}");
    html += F(".msg{display:none;padding:12px;border-radius:10px;font-size:.88em;font-weight:600;margin-top:14px;text-align:center;}");
    html += F(".msg-ok{background:#c6f6d5;color:#276749;}.msg-err{background:#fed7d7;color:#c53030;}.msg-info{background:#bee3f8;color:#2a69ac;}");
    html += F(".divider{border:none;border-top:2px solid #f0f0f0;margin:22px 0;}");
    html += F("</style></head><body><div class='container'>");

    // Header
    html += F("<div class='header'><div class='icon'>&#9992;</div><h1>Telegram Bot</h1>");
    html += F("<p class='subtitle'>Controla el timbre desde Telegram</p>");
    if (strlen(tgToken) > 9 && strlen(tgChatId) > 0) {
      html += F("<div class='badge badge-ok'>&#9679; Activo</div>");
    } else {
      html += F("<div class='badge badge-off'>&#9679; Sin configurar</div>");
    }
    html += F("</div>");

    // Token
    html += F("<div class='field'><label>Token del bot <span style='font-weight:400;font-size:.85em;color:#718096;'>(de @BotFather)</span></label>");
    html += F("<div class='pass-wrap'><input class='inp' type='password' id='tgToken' placeholder='123456789:AAFxxxxxxxxxxxxxxx'>");
    html += F("<button class='eye-btn' type='button' onclick='toggleEye()'>&#128065;</button></div>");
    if (strlen(tgToken) > 9) {
      String masked = String(tgToken).substring(0,6) + "&bull;&bull;&bull;&bull;&bull;&bull;&bull;&bull;&bull;&bull;" + String(tgToken).substring(strlen(tgToken)-4);
      html += F("<div class='hint'>Guardado: <span class='saved-val'>");
      html += masked;
      html += F("</span></div>");
    } else {
      html += F("<div class='hint'>No configurado</div>");
    }
    html += F("</div>");

    // Chat ID
    html += F("<div class='field'><label>Chat ID <span style='font-weight:400;font-size:.85em;color:#718096;'>(de @userinfobot)</span></label>");
    html += F("<input class='inp-plain' type='text' id='tgChat' placeholder='987654321'>");
    if (strlen(tgChatId) > 0) {
      html += F("<div class='hint'>Guardado: <span class='saved-val'>");
      html += String(tgChatId);
      html += F("</span></div>");
    } else {
      html += F("<div class='hint'>No configurado</div>");
    }
    html += F("</div>");

    // Botones 2x2
    html += F("<div class='btn-grid'>");
    html += F("<button class='btn btn-save' id='btnSave' onclick='guardar()'>&#128190; Guardar</button>");
    html += F("<button class='btn btn-test' id='btnTest' onclick='probar()'>&#9992; Probar</button>");
    html += F("<button class='btn btn-del' onclick='borrar()'>&#128465; Borrar</button>");
    html += F("<a href='/' class='btn btn-back' style='display:flex;align-items:center;justify-content:center;text-decoration:none;'>&#8592; Volver</a>");
    html += F("</div>");
    html += F("<div class='msg' id='msg'></div>");

    html += F("<div class='divider'></div>");
    html += F("<div style='font-size:.82em;color:#718096;line-height:1.7;'>");
    html += F("<b style='color:#4a5568;'>Comandos disponibles en Telegram:</b><br>");
    html += F("/estado &mdash; Hora, horario activo e IP<br>");
    html += F("/sonar &mdash; Activa el timbre manualmente<br>");
    html += F("/horario A &mdash; Cambia el horario (A-F u OFF)<br>");
    html += F("/info &mdash; Lista los timbres del horario activo");
    html += F("</div>");

    html += F("</div><script>");
    html += F("function toggleEye(){var i=document.getElementById('tgToken');var b=document.querySelector('.eye-btn');i.type=(i.type==='password')?'text':'password';b.textContent=(i.type==='password')?'&#128065;':'&#128584;';}");
    html += F("function showMsg(t,c){var m=document.getElementById('msg');m.textContent=t;m.className='msg msg-'+c;m.style.display='block';if(c!=='info')setTimeout(()=>m.style.display='none',4000);}");
    html += F("function guardar(){");
    html += F("var t=document.getElementById('tgToken').value.trim();");
    html += F("var c=document.getElementById('tgChat').value.trim();");
    html += F("if(!t||!c){showMsg('Completa el token y el Chat ID.','err');return;}");
    html += F("if(t.length<10){showMsg('El token no parece valido.','err');return;}");
    html += F("document.getElementById('btnSave').disabled=true;");
    html += F("fetch('/save_telegram?token='+encodeURIComponent(t)+'&chat='+encodeURIComponent(c))");
    html += F(".then(r=>r.json()).then(d=>{if(d.ok){showMsg('Guardado correctamente. El bot esta activo.','ok');setTimeout(()=>location.reload(),1500);}else{showMsg('Error al guardar.','err');}document.getElementById('btnSave').disabled=false;})");
    html += F(".catch(()=>{showMsg('Sin respuesta del dispositivo.','err');document.getElementById('btnSave').disabled=false;});}");
    html += F("function probar(){");
    html += F("showMsg('Enviando mensaje de prueba...','info');");
    html += F("document.getElementById('btnTest').disabled=true;");
    html += F("fetch('/test_telegram').then(r=>r.json())");
    html += F(".then(d=>{showMsg(d.ok?'Mensaje enviado correctamente.':'Error: '+d.msg,d.ok?'ok':'err');document.getElementById('btnTest').disabled=false;})");
    html += F(".catch(()=>{showMsg('Sin respuesta.','err');document.getElementById('btnTest').disabled=false;});}");
    html += F("function borrar(){");
    html += F("if(!confirm('Borrar la configuracion de Telegram?'))return;");
    html += F("fetch('/clear_telegram').then(r=>r.ok?location.reload():showMsg('Error al borrar.','err'));}");
    html += F("</script></body></html>");

    server.send(200, "text/html", html);
  });

  server.on("/save_telegram", HTTP_GET, []() {
    if (!isAuthenticated()) return;
    String token = server.arg("token");
    String chat  = server.arg("chat");
    if (token.length() < 10 || chat.length() == 0) {
      server.send(400, "application/json", "{\"ok\":false,\"msg\":\"Datos invalidos\"}");
      return;
    }
    prefs.putString(KEY_TG_TOKEN, token);
    prefs.putString(KEY_TG_CHAT,  chat);
    token.toCharArray(tgToken,  sizeof(tgToken)-1);
    chat.toCharArray(tgChatId, sizeof(tgChatId)-1);
    initTelegramBot();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/test_telegram", HTTP_GET, []() {
    if (!isAuthenticated()) return;
    if (strlen(tgToken) < 10 || strlen(tgChatId) == 0) {
      server.send(200, "application/json", "{\"ok\":false,\"msg\":\"Token o Chat ID no configurado\"}");
      return;
    }
    DateTime now = rtc.now();
    char msg[80];
    snprintf(msg, sizeof(msg), "Prueba desde Timbre. Hora: %02d:%02d:%02d", now.hour(), now.minute(), now.second());
    bool sent = botPtr->sendMessage(tgChatId, msg, "");
    if (sent) server.send(200, "application/json", "{\"ok\":true}");
    else      server.send(200, "application/json", "{\"ok\":false,\"msg\":\"Error al enviar\"}");
  });

  server.on("/clear_telegram", HTTP_GET, []() {
    if (!isAuthenticated()) return;
    prefs.putString(KEY_TG_TOKEN, "");
    prefs.putString(KEY_TG_CHAT,  "");
    memset(tgToken,  0, sizeof(tgToken));
    memset(tgChatId, 0, sizeof(tgChatId));
    server.send(200, "application/json", "{\"ok\":true}");
  });

  // Alias para botÃÂ³n Cambiar WiFi
  server.on("/wifi_reconfig", []() {
    if (!isAuthenticated()) return;
    server.sendHeader("Location", "/wifi_config", true);
    server.send(302, "text/plain", "");
  });

  // Editor Visual de Horarios - v2
  server.on("/schedule_editor", []() {
    if (!isAuthenticated()) return;

    // --- CSS ---
    String html = F("<!DOCTYPE html><html><head>");
    html += F("<meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>");
    html += F("<title>Editor de Horarios</title><style>");
    html += F(":root{--ac:#667eea;--bg:#f0f4f8;--card:#fff;--tx:#2d3748;--mu:#718096;--bd:#e2e8f0;--r:12px;}");
    html += F("*{margin:0;padding:0;box-sizing:border-box;}");
    html += F("body{font-family:'Segoe UI',Arial,sans-serif;background:var(--bg);color:var(--tx);min-height:100vh;}");
    html += F(".topbar{background:var(--ac);color:#fff;padding:13px 18px;display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:10px;}");
    html += F(".topbar h1{font-size:1.05em;font-weight:700;white-space:nowrap;}");
    html += F(".ttabs{display:flex;gap:5px;flex-wrap:wrap;}");
    html += F(".ttab{padding:5px 13px;border:none;border-radius:20px;font-weight:700;cursor:pointer;font-size:.88em;opacity:.5;background:rgba(255,255,255,.2);color:#fff;transition:all .18s;}");
    html += F(".ttab.act{opacity:1;background:#fff;color:var(--ac);}");
    html += F(".main{max-width:860px;margin:0 auto;padding:18px;}");
    html += F(".wcard{background:var(--card);border-radius:var(--r);padding:15px 18px;margin-bottom:14px;box-shadow:0 2px 8px rgba(0,0,0,.07);}");
    html += F(".slbl{font-size:.75em;color:var(--mu);text-transform:uppercase;letter-spacing:.07em;font-weight:700;margin-bottom:10px;}");
    html += F(".wgrid{display:grid;grid-template-columns:repeat(7,1fr);gap:6px;}");
    html += F(".wd{text-align:center;}.wdn{font-size:.7em;color:var(--mu);margin-bottom:3px;}");
    html += F(".wdc{background:var(--ac);color:#fff;border-radius:50%;width:28px;height:28px;display:flex;align-items:center;justify-content:center;font-weight:800;font-size:.8em;margin:0 auto;}");
    html += F(".wdc.z{background:var(--bd);color:var(--mu);}");
    html += F(".addbtn{display:flex;align-items:center;justify-content:center;gap:7px;width:100%;padding:13px;background:var(--ac);color:#fff;border:none;border-radius:var(--r);font-size:.97em;font-weight:700;cursor:pointer;margin-bottom:14px;transition:all .18s;}");
    html += F(".addbtn:hover{filter:brightness(1.1);transform:translateY(-1px);}");
    html += F(".fcard{background:var(--card);border-radius:var(--r);padding:20px;margin-bottom:14px;box-shadow:0 2px 8px rgba(0,0,0,.07);border-top:4px solid var(--ac);display:none;}");
    html += F(".fcard.open{display:block;}");
    html += F(".ftitle{font-size:1em;font-weight:700;color:var(--ac);margin-bottom:16px;}");
    html += F(".fg{margin-bottom:14px;}.fg>label{display:block;margin-bottom:6px;font-weight:600;font-size:.78em;color:var(--mu);text-transform:uppercase;letter-spacing:.05em;}");
    html += F(".tinp{width:100%;padding:11px;border:2px solid var(--bd);border-radius:10px;font-size:1.6em;font-weight:800;text-align:center;color:var(--tx);transition:border-color .18s;}");
    html += F(".tinp:focus{outline:none;border-color:var(--ac);}");
    html += F(".qdrow{display:flex;gap:5px;margin-bottom:7px;}");
    html += F(".qd{padding:4px 9px;border:1.5px solid var(--bd);background:#fff;border-radius:6px;cursor:pointer;font-size:.78em;font-weight:700;color:var(--mu);transition:all .15s;}");
    html += F(".qd:hover{border-color:var(--ac);color:var(--ac);}");
    html += F(".dgrid{display:grid;grid-template-columns:repeat(7,1fr);gap:5px;}");
    html += F(".dbtn{padding:9px 2px;border:2px solid var(--bd);background:#fff;border-radius:8px;cursor:pointer;text-align:center;font-weight:700;font-size:.8em;transition:all .15s;-webkit-tap-highlight-color:transparent;}");
    html += F(".dbtn.on{background:var(--ac);color:#fff;border-color:var(--ac);}");
    html += F(".drow{display:flex;align-items:center;gap:11px;}");
    html += F(".dsl{flex:1;height:6px;border-radius:3px;background:var(--bd);-webkit-appearance:none;appearance:none;cursor:pointer;}");
    html += F(".dsl::-webkit-slider-thumb{-webkit-appearance:none;width:22px;height:22px;border-radius:50%;background:var(--ac);cursor:pointer;}");
    html += F(".dbadge{background:var(--ac);color:#fff;padding:4px 11px;border-radius:20px;font-weight:800;min-width:46px;text-align:center;font-size:.88em;}");
    html += F(".fbtns{display:flex;gap:9px;margin-top:16px;}");
    html += F(".bsave{flex:1;padding:12px;background:var(--ac);color:#fff;border:none;border-radius:9px;font-weight:700;cursor:pointer;font-size:.93em;transition:all .18s;}");
    html += F(".bcanc{padding:12px 16px;background:var(--bd);color:var(--mu);border:none;border-radius:9px;font-weight:700;cursor:pointer;font-size:.93em;transition:all .18s;}");
    html += F(".bsave:hover{filter:brightness(1.1);}.bcanc:hover{background:#cbd5e0;}");
    html += F(".lhdr{display:flex;align-items:center;justify-content:space-between;margin-bottom:11px;}");
    html += F(".lcnt{background:var(--ac);color:#fff;border-radius:20px;padding:2px 10px;font-size:.78em;font-weight:700;}");
    html += F(".sgrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(230px,1fr));gap:11px;}");
    html += F(".sitem{background:var(--card);border-radius:var(--r);padding:15px;box-shadow:0 2px 8px rgba(0,0,0,.07);border-left:4px solid var(--ac);transition:transform .18s;}");
    html += F(".sitem:hover{transform:translateY(-2px);}");
    html += F(".stime{font-size:2em;font-weight:900;line-height:1;margin-bottom:8px;}");
    html += F(".spills{display:flex;flex-wrap:nowrap;gap:3px;margin-bottom:7px;overflow:hidden;}");
    html += F(".pill{padding:2px 4px;border-radius:20px;font-size:.68em;font-weight:700;white-space:nowrap;}");
    html += F(".pill.on{background:var(--ac);color:#fff;}.pill.off{background:var(--bd);color:var(--mu);}");
    html += F(".dbar-bg{height:4px;background:var(--bd);border-radius:2px;margin-bottom:5px;}");
    html += F(".dbar{height:4px;background:var(--ac);border-radius:2px;}");
    html += F(".dlbl{font-size:.72em;color:var(--mu);margin-bottom:10px;}");
    html += F(".iacts{display:flex;gap:5px;}");
    html += F(".be{flex:1;padding:7px;background:#fff3e0;color:#bf360c;border:none;border-radius:7px;cursor:pointer;font-weight:700;font-size:.8em;transition:all .15s;}");
    html += F(".bdup{flex:1;padding:7px;background:#e3f2fd;color:#0d47a1;border:none;border-radius:7px;cursor:pointer;font-weight:700;font-size:.8em;transition:all .15s;}");
    html += F(".bdel{padding:7px 9px;background:#ffebee;color:#b71c1c;border:none;border-radius:7px;cursor:pointer;font-weight:700;font-size:.8em;transition:all .15s;}");
    html += F(".be:hover,.bdup:hover,.bdel:hover{transform:translateY(-1px);filter:brightness(.94);}");
    html += F(".empty{text-align:center;padding:38px 20px;color:var(--mu);}");
    html += F(".eico{font-size:2.5em;margin-bottom:9px;}.etxt{font-size:.97em;font-weight:700;margin-bottom:4px;}.esub{font-size:.83em;}");
    html += F(".atoggle{text-align:center;margin:18px 0 9px;cursor:pointer;color:var(--mu);font-size:.88em;display:flex;align-items:center;justify-content:center;gap:5px;}");
    html += F(".atoggle:hover{color:var(--ac);}");
    html += F(".abox{background:var(--card);padding:15px;border-radius:var(--r);box-shadow:0 2px 8px rgba(0,0,0,.07);display:none;}");
    html += F(".abox.open{display:block;}");
    html += F(".abox textarea{width:100%;min-height:105px;padding:9px;border:2px solid var(--bd);border-radius:8px;font-family:monospace;font-size:.86em;resize:vertical;}");
    html += F(".bimp{width:100%;margin-top:7px;padding:10px;background:var(--ac);color:#fff;border:none;border-radius:8px;font-weight:700;cursor:pointer;font-size:.9em;}");
    html += F(".mov{position:fixed;inset:0;background:rgba(0,0,0,.48);display:flex;align-items:center;justify-content:center;z-index:999;opacity:0;pointer-events:none;transition:opacity .18s;}");
    html += F(".mov.show{opacity:1;pointer-events:all;}");
    html += F(".mdl{background:#fff;border-radius:16px;padding:26px;max-width:290px;width:90%;text-align:center;transform:scale(.9);transition:transform .18s;}");
    html += F(".mov.show .mdl{transform:scale(1);}");
    html += F(".mico{font-size:2.3em;margin-bottom:7px;}.mtitle{font-size:1.02em;font-weight:700;margin-bottom:5px;}.msub{color:var(--mu);font-size:.86em;margin-bottom:16px;}");
    html += F(".mbtns{display:flex;gap:9px;}");
    html += F(".mcnl{flex:1;padding:11px;background:var(--bd);color:var(--mu);border:none;border-radius:9px;font-weight:700;cursor:pointer;}");
    html += F(".mconf{flex:1;padding:11px;background:#f56565;color:#fff;border:none;border-radius:9px;font-weight:700;cursor:pointer;}");
    html += F(".toastc{position:fixed;bottom:18px;right:18px;display:flex;flex-direction:column-reverse;gap:7px;z-index:1000;}");
    html += F(".toast{background:#2d3748;color:#fff;padding:10px 15px;border-radius:9px;font-size:.86em;font-weight:600;box-shadow:0 4px 12px rgba(0,0,0,.2);animation:tIn .22s ease;max-width:250px;}");
    html += F(".toast.ok{background:#276749;}.toast.err{background:#c53030;}");
    html += F("@keyframes tIn{from{transform:translateX(110%);opacity:0}to{transform:translateX(0);opacity:1}}");
    html += F("@media(max-width:560px){.main{padding:11px;}.topbar{flex-direction:column;align-items:flex-start;}.ttabs{width:100%;justify-content:center;}.sgrid{grid-template-columns:1fr;}.dbtn{padding:12px 1px;font-size:.75em;}}");
    html += F("</style></head><body>");

    // TOPBAR
    html += F("<div class='topbar'><h1>&#128276; Editor de Horarios</h1><div class='ttabs'>");
    for (int i = 0; i < 6; i++) {
      html += String("<button class='ttab' data-type='") + horarioLabels[i]
            + String("' onclick='setType(\"") + horarioLabels[i]
            + String("\")'>" ) + horarioLabels[i] + String("</button>");
    }
    html += F("</div></div>");

    // MAIN
    html += F("<div class='main'>");
    html += F("<div class='wcard'><div class='slbl'>Timbres por dia esta semana</div><div class='wgrid' id='wGrid'></div></div>");
    html += F("<button class='addbtn' onclick='showForm()'>&#43; Agregar Nuevo Timbre</button>");

    // FORM CARD
    html += F("<div id='fCard' class='fcard'>");
    html += F("<div class='ftitle' id='fTitle'>&#128276; Nuevo Timbre</div>");
    html += F("<div class='fg'><label>&#128336; Hora</label><input type='time' id='tInp' class='tinp' value='07:00'></div>");
    html += F("<div class='fg'><label>&#128197; Dias</label>");
    html += F("<div class='qdrow'>");
    html += F("<button class='qd' onclick='qSel(0)'>L&ndash;V</button>");
    html += F("<button class='qd' onclick='qSel(1)'>Todos</button>");
    html += F("<button class='qd' onclick='qSel(2)'>Ninguno</button>");
    html += F("</div><div class='dgrid'>");
    const char* dN[7] = {"Lun","Mar","Mie","Jue","Vie","Sab","Dom"};
    for (int i = 0; i < 7; i++) {
      html += String("<div class='dbtn' id='d") + i
            + String("' onclick='tDay(") + i + String(")'>") + dN[i] + String("</div>");
    }
    html += F("</div></div>");
    html += F("<div class='fg'><label>&#9201; Duracion</label>");
    html += F("<div class='drow'><input type='range' class='dsl' id='dur' min='1' max='10' value='5' oninput='uDur()'>");
    html += F("<span class='dbadge' id='dBadge'>5s</span></div></div>");
    html += F("<div class='fbtns'>");
    html += F("<button class='bsave' onclick='saveSched()'>&#128190; Guardar</button>");
    html += F("<button class='bcanc' onclick='hideForm()'>&#10005; Cancelar</button>");
    html += F("</div></div>");

    // LIST
    html += F("<div class='lhdr'><div class='slbl'>Timbres programados</div><span class='lcnt' id='lCnt'>0</span></div>");
    html += F("<div id='sList'></div>");

    // ADVANCED
    html += F("<div class='atoggle' onclick='togAdv()'>&#9881; Modo Avanzado (texto)</div>");
    html += F("<div id='aBox' class='abox'>");
    html += F("<div style='color:var(--mu);font-size:.8em;margin-bottom:5px;'>Formato: TIPO,HH,MM,LMMJVSD,seg &nbsp;ej: A,07,30,1110000,5</div>");
    html += F("<textarea id='aTxt' placeholder='A,07,00,1110011,5'></textarea>");
    html += F("<button class='bimp' onclick='impTxt()'>&#128229; Importar desde texto</button>");
    html += F("</div></div>"); // .main

    // DELETE MODAL
    html += F("<div class='mov' id='dMod'><div class='mdl'>");
    html += F("<div class='mico'>&#128465;</div>");
    html += F("<div class='mtitle'>Eliminar timbre</div>");
    html += F("<div class='msub'>Esta accion no se puede deshacer</div>");
    html += F("<div class='mbtns'><button class='mcnl' onclick='cnlDel()'>Cancelar</button>");
    html += F("<button class='mconf' onclick='exDel()'>Eliminar</button></div></div></div>");

    // TOASTS
    html += F("<div class='toastc' id='tC'></div>");

    // HIDDEN SELECT (API compat)
    html += F("<select id='sType' style='display:none'>");
    for (int i = 0; i < 6; i++) {
      html += String("<option value='") + horarioLabels[i] + String("'>") + horarioLabels[i] + String("</option>");
    }
    html += F("</select>");

    // --- JAVASCRIPT ---
    html += F("<script>");
    html += F("var TC={A:'#667eea',B:'#48bb78',C:'#ed8936',D:'#f56565',E:'#9f7aea',F:'#4299e1'};");
    html += F("var DN=['Lun','Mar','Mie','Jue','Vie','Sab','Dom'];");
    html += F("var sc=[],eId=null,dId=null,ct='A';");

    html += F("function setType(t){ct=t;");
    html += F("document.documentElement.style.setProperty('--ac',TC[t]);");
    html += F("document.querySelectorAll('.ttab').forEach(function(e){e.classList.toggle('act',e.dataset.type===t);});");
    html += F("document.getElementById('sType').value=t;loadSc();}");

    html += F("function loadSc(){");
    html += F("fetch('/api/schedules').then(function(r){return r.json();}).then(function(data){");
    html += F("sc=data.filter(function(s){return s.type===ct;});render();");
    html += F("}).catch(function(){toast('Error de conexion','err');});}");

    html += F("function render(){renList();renWeek();updAdv();}");

    html += F("function renList(){");
    html += F("var el=document.getElementById('sList');");
    html += F("document.getElementById('lCnt').textContent=sc.length;");
    html += F("if(!sc.length){");
    html += F("el.innerHTML='<div class=\"empty\"><div class=\"eico\">&#128276;</div><div class=\"etxt\">Sin timbres programados</div><div class=\"esub\">Pulsa Agregar para crear el primero</div></div>';");
    html += F("return;}");
    html += F("var s=sc.slice().sort(function(a,b){return(a.hour*60+a.minute)-(b.hour*60+b.minute);});");
    html += F("var h='<div class=\"sgrid\">';");
    html += F("s.forEach(function(x){");
    html += F("var hh=String(x.hour).padStart(2,'0'),mm=String(x.minute).padStart(2,'0');");
    html += F("var pils='';x.days.forEach(function(d,i){pils+='<span class=\"pill '+(d?'on':'off')+'\">'+DN[i]+'</span>';});");
    html += F("var pct=(x.duration/10)*100;");
    html += F("h+='<div class=\"sitem\">';");
    html += F("h+='<div class=\"stime\">'+hh+':'+mm+'</div>';");
    html += F("h+='<div class=\"spills\">'+pils+'</div>';");
    html += F("h+='<div class=\"dbar-bg\"><div class=\"dbar\" style=\"width:'+pct+'%\"></div></div>';");
    html += F("h+='<div class=\"dlbl\">Duracion: '+x.duration+'s</div>';");
    html += F("h+='<div class=\"iacts\">';");
    html += F("h+='<button class=\"be\" onclick=\"editS('+x.id+')\">&#9998; Editar</button>';");
    html += F("h+='<button class=\"bdup\" onclick=\"dupS('+x.id+')\">&#10697; Dup</button>';");
    html += F("h+='<button class=\"bdel\" onclick=\"askDel('+x.id+')\">&#128465;</button>';");
    html += F("h+='</div></div>';});");
    html += F("el.innerHTML=h+'</div>';}");

    html += F("function renWeek(){");
    html += F("var c=[0,0,0,0,0,0,0];");
    html += F("sc.forEach(function(s){s.days.forEach(function(d,i){if(d)c[i]++;});});");
    html += F("var h='';c.forEach(function(n,i){");
    html += F("h+='<div class=\"wd\"><div class=\"wdn\">'+DN[i]+'</div><div class=\"wdc'+(n===0?' z':'')+'\">'+n+'</div></div>';});");
    html += F("document.getElementById('wGrid').innerHTML=h;}");

    html += F("function showForm(){eId=null;");
    html += F("document.getElementById('tInp').value='07:00';");
    html += F("document.getElementById('dur').value=5;uDur();");
    html += F("for(var i=0;i<7;i++)document.getElementById('d'+i).classList.remove('on');");
    html += F("document.getElementById('fTitle').textContent='Nuevo Timbre';");
    html += F("document.getElementById('fCard').classList.add('open');");
    html += F("document.getElementById('fCard').scrollIntoView({behavior:'smooth'});}");

    html += F("function hideForm(){document.getElementById('fCard').classList.remove('open');}");

    html += F("function qSel(m){for(var i=0;i<7;i++){");
    html += F("var a=(m===0&&i<5)||(m===1);document.getElementById('d'+i).classList.toggle('on',a);}}");

    html += F("function tDay(i){document.getElementById('d'+i).classList.toggle('on');}");
    html += F("function uDur(){document.getElementById('dBadge').textContent=document.getElementById('dur').value+'s';}");

    html += F("function saveSched(){");
    html += F("var tv=document.getElementById('tInp').value;");
    html += F("if(!tv){toast('Selecciona una hora','err');return;}");
    html += F("var parts=tv.split(':'),h=parseInt(parts[0]),m=parseInt(parts[1]);");
    html += F("var dur=parseInt(document.getElementById('dur').value);");
    html += F("var days=[0,0,0,0,0,0,0],ok=false;");
    html += F("for(var i=0;i<7;i++){if(document.getElementById('d'+i).classList.contains('on')){days[i]=1;ok=true;}}");
    html += F("if(!ok){toast('Selecciona al menos un dia','err');return;}");
    html += F("if(eId!==null){");
    html += F("var idx=sc.findIndex(function(s){return s.id===eId;});");
    html += F("if(idx>=0)sc[idx]={id:eId,type:ct,hour:h,minute:m,days:days,duration:dur};");
    html += F("}else{sc.push({id:Date.now(),type:ct,hour:h,minute:m,days:days,duration:dur});}");
    html += F("saveESP();hideForm();}");

    html += F("function editS(id){");
    html += F("var s=sc.find(function(x){return x.id===id;});if(!s)return;eId=id;");
    html += F("document.getElementById('tInp').value=String(s.hour).padStart(2,'0')+':'+String(s.minute).padStart(2,'0');");
    html += F("document.getElementById('dur').value=s.duration;uDur();");
    html += F("for(var i=0;i<7;i++)document.getElementById('d'+i).classList.toggle('on',s.days[i]===1);");
    html += F("document.getElementById('fTitle').textContent='Editar Timbre';");
    html += F("document.getElementById('fCard').classList.add('open');");
    html += F("document.getElementById('fCard').scrollIntoView({behavior:'smooth'});}");

    html += F("function askDel(id){dId=id;document.getElementById('dMod').classList.add('show');}");
    html += F("function cnlDel(){dId=null;document.getElementById('dMod').classList.remove('show');}");
    html += F("function exDel(){if(dId===null)return;");
    html += F("sc=sc.filter(function(s){return s.id!==dId;});");
    html += F("dId=null;document.getElementById('dMod').classList.remove('show');saveESP();}");

    html += F("function dupS(id){");
    html += F("var s=sc.find(function(x){return x.id===id;});if(!s)return;");
    html += F("sc.push({id:Date.now(),type:s.type,hour:s.hour,minute:s.minute,days:s.days.slice(),duration:s.duration});");
    html += F("saveESP();}");

    html += F("function saveESP(){");
    html += F("var f=sc.filter(function(s){return s.type===ct;}).sort(function(a,b){return(a.hour*60+a.minute)-(b.hour*60+b.minute);});");
    html += F("var txt=f.map(function(s){return s.type+','+String(s.hour).padStart(2,'0')+','+String(s.minute).padStart(2,'0')+','+s.days.join('')+','+s.duration;}).join('\\n');");
    html += F("fetch('/api/save_schedules',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},");
    html += F("body:'horarios='+encodeURIComponent(txt)+'&tipo='+encodeURIComponent(ct)})");
    html += F(".then(function(r){return r.json();}).then(function(d){");
    html += F("if(d.success)toast(d.message,'ok');else toast(d.message,'err');render();");
    html += F("}).catch(function(){toast('Error de conexion','err');});}");

    html += F("function toast(msg,type){");
    html += F("var c=document.getElementById('tC'),t=document.createElement('div');");
    html += F("t.className='toast '+(type||'');t.textContent=msg;c.appendChild(t);");
    html += F("setTimeout(function(){t.remove();},3200);}");

    html += F("function togAdv(){document.getElementById('aBox').classList.toggle('open');}");

    html += F("function updAdv(){");
    html += F("document.getElementById('aTxt').value=sc.filter(function(s){return s.type===ct;}).map(function(s){");
    html += F("return s.type+','+String(s.hour).padStart(2,'0')+','+String(s.minute).padStart(2,'0')+','+s.days.join('')+','+s.duration;}).join('\\n');}");

    html += F("function impTxt(){");
    html += F("var lines=document.getElementById('aTxt').value.split('\\n').filter(function(l){return l.trim();});");
    html += F("try{sc=sc.filter(function(s){return s.type!==ct;});");
    html += F("lines.forEach(function(l){var p=l.split(',');var t=p[0],h=p[1],m=p[2],d=p[3],dur=p[4];");
    html += F("if(t===ct){sc.push({id:Date.now()+Math.random(),type:t,hour:parseInt(h),minute:parseInt(m),days:d.split('').map(Number),duration:parseInt(dur)});}});");
    html += F("saveESP();}catch(e){toast('Error en el formato','err');}}");

    html += F("window.addEventListener('message',function(e){if(e.data&&e.data.type==='scheduleType')setType(e.data.value);});");
    html += F("setType('A');");
    html += F("</script></body></html>");

    server.send(200, "text/html", html);
  });


  // API: Obtener horarios
  server.on("/api/schedules", HTTP_GET, handleGetSchedules);
  // API: Guardar horarios
  server.on("/api/save_schedules", HTTP_POST, handleSaveSchedules);

  // Endpoint leer horarios (por si se quiere usar manualmente)
  server.on("/leer_horarios", HTTP_GET, []() {
    if (!isAuthenticated()) return;

    String out;
    for (int i = 0; i < numHorarios; i++) {
      char diasStr[8];
      for (int j = 0; j < 7; j++) diasStr[j] = ((horarios[i].diasSemana >> j) & 1) ? '1' : '0';
      diasStr[7] = '\0';
      char line[40];
      snprintf(line, sizeof(line), "%c,%02d,%02d,%s,%d\n",
               horarios[i].tipo, horarios[i].hora, horarios[i].minuto, diasStr, horarios[i].duracion);
      out += line;
    }
    server.sendHeader("Content-Disposition", "inline; filename=horarios.txt");
    server.send(200, "text/plain", out);
  });

  // DuraciÃÂ³n manual (con banner)
  server.on("/set_manual_duration", HTTP_GET, []() {
    if (!isAuthenticated()) return;
    if (server.hasArg("sec")) {
      int v = server.arg("sec").toInt();
      if (v >= 1 && v <= 10) {
        duracionTimbreManual = v;
        saveDuracionManualToPrefs();

        char linea2[17];
        snprintf(linea2, sizeof(linea2), "Prog: %02d s", v);
        showBanner("Duracion timbre", linea2, 2000);
        mostrarPantallaPrincipal();
      }
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/get_manual_duration", HTTP_GET, []() {
    if (!isAuthenticated()) return;
    String json = String("{\"sec\":") + duracionTimbreManual + "}";
    server.send(200, "application/json", json);
  });

  // ===== CONFIG WiFi mejorada (no rompe W/w y muestra contraseÃÂ±a) =====
  server.on("/wifi_config", []() {
    if (!isAuthenticated()) return;

    Serial.println("Iniciando escaneo WiFi...");

    WiFiMode_t prevMode = WiFi.getMode();
    if (prevMode != WIFI_AP_STA) {
      WiFi.mode(WIFI_AP_STA);
      delay(100);
    }

    esp_task_wdt_reset();
    int n = WiFi.scanNetworks(false, true);
    esp_task_wdt_reset();

    String html = F("<!DOCTYPE html><html><head><title>Configurar WiFi - Timbre</title><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>");
    html += F("<style>");
    html += F("*{box-sizing:border-box;margin:0;padding:0;}");
    html += F("body{font-family:'Segoe UI',Arial,sans-serif;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}");
    html += F(".container{background:#fff;border-radius:20px;padding:35px;max-width:480px;width:100%;box-shadow:0 20px 40px rgba(0,0,0,0.15);}");
    html += F(".header{text-align:center;margin-bottom:28px;}");
    html += F(".icon{font-size:2.8em;margin-bottom:10px;}");
    html += F("h1{color:#2d3748;font-size:1.7em;margin-bottom:6px;}");
    html += F(".subtitle{color:#718096;font-size:.95em;}");
    html += F(".field{margin-bottom:18px;}");
    html += F(".field label{display:block;margin-bottom:7px;color:#4a5568;font-weight:600;font-size:.95em;}");
    html += F("select,.inp{width:100%;padding:13px 15px;border:2px solid #e2e8f0;border-radius:10px;font-size:1em;transition:border-color .2s;background:#fff;color:#2d3748;}");
    html += F("select:focus,.inp:focus{outline:none;border-color:#667eea;box-shadow:0 0 0 3px rgba(102,126,234,0.12);}");
    html += F(".pass-wrap{position:relative;}");
    html += F(".pass-wrap .inp{padding-right:50px;}");
    html += F(".eye-btn{position:absolute;right:14px;top:50%;transform:translateY(-50%);background:none;border:none;cursor:pointer;font-size:1.2em;color:#718096;padding:4px;width:auto;margin:0;}");
    html += F(".eye-btn:hover{color:#667eea;}");
    html += F(".selected-net{display:none;background:#eef2ff;border:1.5px solid #667eea;border-radius:10px;padding:10px 14px;margin-bottom:18px;font-size:.9em;color:#4338ca;font-weight:600;}");
    html += F(".selected-net.show{display:flex;align-items:center;gap:8px;}");
    html += F(".rssi-bar{display:inline-flex;gap:2px;align-items:flex-end;height:16px;margin-right:4px;}");
    html += F(".rssi-bar span{width:4px;background:#667eea;border-radius:2px;}");
    html += F(".btn-connect{width:100%;padding:14px;background:linear-gradient(135deg,#667eea,#764ba2);color:#fff;border:none;border-radius:10px;font-size:1.05em;font-weight:700;cursor:pointer;transition:all .2s;margin-top:6px;}");
    html += F(".btn-connect:hover{transform:translateY(-2px);box-shadow:0 8px 20px rgba(102,126,234,0.35);}");
    html += F(".btn-connect:disabled{opacity:.6;cursor:not-allowed;transform:none;}");
    html += F(".msg{display:none;padding:12px 15px;border-radius:10px;font-size:.9em;font-weight:600;margin-bottom:16px;text-align:center;}");
    html += F(".msg.err{background:#fff0f0;border:1.5px solid #fc8181;color:#c53030;display:block;}");
    html += F(".msg.ok{background:#f0fff4;border:1.5px solid #68d391;color:#276749;display:block;}");
    html += F(".divider{border:none;border-top:2px solid #f0f0f0;margin:24px 0;}");
    html += F(".maintenance{background:#fffbeb;border:1.5px solid #fcd34d;border-radius:12px;padding:18px;}");
    html += F(".maintenance h3{color:#92400e;font-size:1em;margin-bottom:6px;}");
    html += F(".maintenance p{color:#78350f;font-size:.85em;margin-bottom:12px;}");
    html += F(".btn-danger{width:100%;padding:12px;background:linear-gradient(135deg,#e74c3c,#c0392b);color:#fff;border:none;border-radius:10px;font-size:.95em;font-weight:700;cursor:pointer;transition:all .2s;}");
    html += F(".btn-danger:hover{transform:translateY(-2px);box-shadow:0 6px 16px rgba(231,76,60,0.35);}");
    html += F("</style></head><body>");
    html += F("<div class='container'>");
    html += F("<div class='header'><div class='icon'>&#128246;</div><h1>Configurar WiFi</h1>");
    html += F("<p class='subtitle'>Conecta tu timbre autom&aacute;tico a internet</p></div>");

    // Mensaje de error/ok dinÃÂ¡mico
    html += F("<div id='msg' class='msg'></div>");

    html += F("<form id='wifiForm' onsubmit='return enviar(event)'>");

    // Red WiFi
    html += F("<div class='field'><label>&#128246; Red WiFi disponible</label>");
    html += F("<select name='ssid' id='ssid' required onchange='redSeleccionada(this)'>");
    html += F("<option value=''>-- Selecciona una red --</option>");

    if (n <= 0) {
      html += F("<option value=''>&#10060; No se encontraron redes</option>");
    } else {
      for (int i = 0; i < n; ++i) {
        String ssid = WiFi.SSID(i);
        ssid.replace("&", "&amp;"); ssid.replace("<", "&lt;"); ssid.replace(">", "&gt;"); ssid.replace("'", "&#39;");
        int rssi = WiFi.RSSI(i);
        String bars = "";
        if (rssi > -50) bars = "[|||]";
        else if (rssi > -65) bars = "[|| ]";
        else if (rssi > -75) bars = "[|  ]";
        else bars = "[   ]";
        html += F("<option value='"); html += ssid;
        html += "' data-rssi='"; html += String(rssi); html += F("'>");
        html += bars + " " + ssid + " (" + String(rssi) + " dBm)";
        html += F("</option>");
      }
    }
    html += F("</select></div>");

    // Red seleccionada (confirmaciÃÂ³n visual)
    html += F("<div id='selectedNet' class='selected-net'>&#10003; Red seleccionada: <span id='netName'></span></div>");

    // ContraseÃÂ±a
    html += F("<div class='field'><label>&#128272; Contrase&ntilde;a WiFi</label>");
    html += F("<div class='pass-wrap'>");
    html += F("<input class='inp' type='password' name='pass' id='pass' placeholder='Ingresa la contrase&ntilde;a' autocomplete='off'>");
    html += F("<button type='button' class='eye-btn' onclick='togglePass()' title='Mostrar/ocultar'>&#128065;</button>");
    html += F("</div></div>");

    // BotÃÂ³n conectar
    html += F("<button type='submit' class='btn-connect' id='btnConnect'>&#128246; Conectar y Guardar</button>");
    html += F("</form>");

    // Mantenimiento
    html += F("<hr class='divider'>");
    html += F("<div class='maintenance'>");
    html += F("<h3>&#9881; Mantenimiento WiFi</h3>");
    html += F("<p>&iquest;Problemas de conexi&oacute;n? Limpia las redes guardadas e ingresa nuevamente.</p>");
    html += F("<form action='/clear_wifi' method='POST' onsubmit='return confirm(\"&iquest;Confirmas borrar las redes WiFi guardadas?\")'>");
    html += F("<button type='submit' class='btn-danger'>&#128465; Borrar Redes WiFi Guardadas</button>");
    html += F("</form></div>");
    html += F("</div>");

    html += F("<script>");
    // Mostrar/ocultar contraseÃÂ±a
    html += F("function togglePass(){var p=document.getElementById('pass');var e=document.querySelector('.eye-btn');if(!p)return;p.type=(p.type==='password')?'text':'password';e.textContent=(p.type==='password')?'\\uD83D\\uDC41':'\\uD83D\\uDE48';}");
    // ConfirmaciÃÂ³n visual de red seleccionada
    html += F("function redSeleccionada(s){var d=document.getElementById('selectedNet');var n=document.getElementById('netName');if(s.value){d.classList.add('show');n.textContent=s.options[s.selectedIndex].text.replace(/^\\[.*?\\]\\s*/,'').split('(')[0].trim();}else{d.classList.remove('show');}}");
    // EnvÃÂ­o con validaciÃÂ³n y feedback
    html += F("function enviar(e){e.preventDefault();");
    html += F("var ssid=document.getElementById('ssid').value;");
    html += F("var pass=document.getElementById('pass').value;");
    html += F("var msg=document.getElementById('msg');");
    html += F("var btn=document.getElementById('btnConnect');");
    html += F("if(!ssid){showMsg('Debes seleccionar una red WiFi.','err');return false;}");
    html += F("if(pass.length<8){showMsg('La contrase&ntilde;a debe tener al menos 8 caracteres.','err');return false;}");
    html += F("btn.disabled=true;btn.textContent='Conectando...';");
    html += F("var fd=new FormData();fd.append('ssid',ssid);fd.append('pass',pass);");
    html += F("fetch('/save_wifi',{method:'POST',body:fd}).then(function(r){");
    html += F("if(r.ok){showMsg('&#10003; Credenciales guardadas. El timbre se reinicia...','ok');");
    html += F("}else{showMsg('&#10007; Error al guardar. Verifica los datos e intenta de nuevo.','err');btn.disabled=false;btn.textContent='&#128246; Conectar y Guardar';}");
    html += F("}).catch(function(){showMsg('&#10007; Sin respuesta del timbre. Intenta de nuevo.','err');btn.disabled=false;btn.textContent='&#128246; Conectar y Guardar';});}");
    html += F("function showMsg(t,c){var m=document.getElementById('msg');m.innerHTML=t;m.className='msg '+c;}");
    html += F("</script>");
    html += F("</body></html>");

    WiFi.scanDelete();
    WiFi.mode(prevMode);  // vuelve al modo anterior

    server.send(200, "text/html", html);
  });

  server.on("/save_wifi", HTTP_POST, []() { if (!isAuthenticated()) return;
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    if (ssid.length() > 0 && pass.length() >= 8) {
      prefs.putString(KEY_SSID, ssid);
      prefs.putString(KEY_PASS, pass);
      server.send(200, "text/plain", "Credenciales guardadas. Reiniciando...");
      delay(1000);
      ESP.restart();
    } else {
      server.send(400, "text/plain", "Error: SSID o contrase&ntilde;a inv&aacute;lidos");
    }
  });

  server.on("/clear_wifi", HTTP_POST, []() { if (!isAuthenticated()) return;
    prefs.putString(KEY_SSID, "");
    prefs.putString(KEY_PASS, "");
    server.send(200, "text/plain", "Redes borradas. Reiniciando...");
    delay(1000);
    ESP.restart();
  });

  server.on("/change_horario", HTTP_GET, []() { if (!isAuthenticated()) return;
    if (server.hasArg("h")) {
      int h = server.arg("h").toInt();
      if (h >= 0 && h <= 6) {
        horarioActual = h;
        prefs.putInt(KEY_HORARIO_ACTUAL, horarioActual);
        updateLcdFeedback();
        mostrarPantallaPrincipal();
      }
    }
    server.sendHeader("Location", "/", true);
    server.send(302, "text/plain", "");
  });

  server.on("/manual_timbre", HTTP_GET, []() { if (!isAuthenticated()) return;
    digitalWrite(timbre1, HIGH);
    lcd.clear(); lcd.print(F(" Timbre  Manual "));

    unsigned long inicioTimbre = millis();
    while (millis() - inicioTimbre < (unsigned long)duracionTimbreManual * 1000) {
      esp_task_wdt_reset();
      delay(100);
    }

    digitalWrite(timbre1, LOW);
    lcd.clear(); mostrarPantallaPrincipal();
    server.sendHeader("Location", "/", true);
    server.send(302, "text/plain", "");
  });

  // Setear hora manual desde la web (banner)
  server.on("/set_time", HTTP_GET, []() { if (!isAuthenticated()) return;
    if (server.hasArg("year") && server.hasArg("month") && server.hasArg("day") &&
        server.hasArg("hour") && server.hasArg("minute") && server.hasArg("second")) {
      int y = server.arg("year").toInt(), mo = server.arg("month").toInt(), d = server.arg("day").toInt();
      int h = server.arg("hour").toInt(), mi = server.arg("minute").toInt(), s = server.arg("second").toInt();
      if (y >= 2000 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 && h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59) {
        rtc.adjust(DateTime(y, mo, d, h, mi, s));
        showBanner(F("  HORA Y FECHA  "), F("  SINCRONIZADA  "), 2000);
        mostrarPantallaPrincipal();
      }
    }
    server.sendHeader("Location", "/", true);
    server.send(302, "text/plain", "");
  });

  server.on("/get_next_bell", HTTP_GET, []() { if (!isAuthenticated()) return;
    DateTime now = rtc.now();
    int proximaHora = -1, proximoMinuto = -1;
    long menorDiferencia = 24L * 60 * 60 + 1;
    byte bitIndex = (now.dayOfTheWeek() == 0) ? 6 : now.dayOfTheWeek() - 1;
    char tipoBuscado = horarioLabels[horarioActual][0];
    long segundosActual = now.hour() * 3600L + now.minute() * 60L + now.second();

    for (int i = 0; i < numHorarios; i++) {
      if (horarios[i].tipo == tipoBuscado && (horarios[i].diasSemana & (1 << bitIndex))) {
        long segundosHorario = horarios[i].hora * 3600L + horarios[i].minuto * 60L;
        long dif = segundosHorario - segundosActual;
        if (dif > 0 && dif < menorDiferencia) {
          menorDiferencia = dif;
          proximaHora = horarios[i].hora;
          proximoMinuto = horarios[i].minuto;
        }
      }
    }

    String json = F("{\"hora\":\"");
    if (proximaHora != -1) {
      char horaStr[6];
      snprintf(horaStr, sizeof(horaStr), "%02d:%02d", proximaHora, proximoMinuto);
      json += horaStr;
    } else {
      json += "--:--";
    }
    json += F("\"}");

    server.send(200, "application/json", json);
  });

  // ===== OTA por web personalizado =====
  server.on("/update", HTTP_GET, []() {
    if (!isAuthenticated()) return;

    String html = F("<!DOCTYPE html><html><head><title>Actualizar Firmware - Timbre</title>");
    html += F("<meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>");
    html += F("<style>");
    html += F("*{box-sizing:border-box;margin:0;padding:0;}");
    html += F("body{font-family:Segoe UI,Arial,sans-serif;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}");
    html += F(".container{background:#fff;border-radius:20px;padding:35px;max-width:480px;width:100%;box-shadow:0 20px 40px rgba(0,0,0,0.15);}");
    html += F(".header{text-align:center;margin-bottom:28px;}");
    html += F(".icon{font-size:2.8em;margin-bottom:10px;}");
    html += F("h1{color:#2d3748;font-size:1.7em;margin-bottom:6px;}");
    html += F(".subtitle{color:#718096;font-size:.95em;}");
    html += F(".info-box{background:#f8f9fa;border-radius:12px;padding:16px;margin-bottom:24px;}");
    html += F(".info-row{display:flex;justify-content:space-between;align-items:center;padding:5px 0;font-size:.9em;}");
    html += F(".info-row:not(:last-child){border-bottom:1px solid #e2e8f0;}");
    html += F(".info-label{color:#718096;}");
    html += F(".info-val{color:#2d3748;font-weight:600;}");
    html += F(".drop-zone{border:2px dashed #cbd5e0;border-radius:14px;padding:32px 20px;text-align:center;cursor:pointer;transition:all .2s;margin-bottom:20px;}");
    html += F(".drop-zone:hover,.drop-zone.drag{border-color:#667eea;background:#f0f4ff;}");
    html += F(".drop-zone .dz-icon{font-size:2.5em;margin-bottom:10px;}");
    html += F(".drop-zone .dz-text{color:#718096;font-size:.95em;}");
    html += F(".drop-zone .dz-hint{color:#a0aec0;font-size:.8em;margin-top:6px;}");
    html += F(".file-selected{display:none;background:#eef2ff;border:2px solid #667eea;border-radius:14px;padding:16px 20px;margin-bottom:20px;align-items:center;gap:12px;}");
    html += F(".file-selected.show{display:flex;}");
    html += F(".file-icon{font-size:2em;}");
    html += F(".file-info{flex:1;}");
    html += F(".file-name{font-weight:700;color:#2d3748;font-size:.95em;word-break:break-all;}");
    html += F(".file-size{color:#667eea;font-size:.82em;margin-top:3px;}");
    html += F(".file-ok{color:#38a169;font-size:.8em;font-weight:700;margin-top:3px;}");
    html += F(".file-warn{color:#e53e3e;font-size:.8em;font-weight:700;margin-top:3px;}");
    html += F(".btn-upload{width:100%;padding:15px;background:linear-gradient(135deg,#667eea,#764ba2);color:#fff;border:none;border-radius:12px;font-size:1.05em;font-weight:700;cursor:pointer;transition:all .2s;display:flex;align-items:center;justify-content:center;gap:8px;}");
    html += F(".btn-upload:hover:not(:disabled){transform:translateY(-2px);box-shadow:0 8px 20px rgba(102,126,234,.35);}");
    html += F(".btn-upload:disabled{opacity:.5;cursor:not-allowed;transform:none;}");
    html += F(".progress-wrap{display:none;margin-top:20px;}");
    html += F(".progress-label{display:flex;justify-content:space-between;font-size:.85em;color:#718096;margin-bottom:6px;}");
    html += F(".progress-bar-bg{background:#e2e8f0;border-radius:20px;height:12px;overflow:hidden;}");
    html += F(".progress-bar{height:12px;border-radius:20px;background:linear-gradient(90deg,#667eea,#764ba2);width:0%;transition:width .3s ease;}");
    html += F(".progress-bar.indeterminate{animation:indeterminate 1.4s infinite;}");
    html += F("@keyframes indeterminate{0%{width:0%;margin-left:0}50%{width:60%;margin-left:20%}100%{width:0%;margin-left:100%}}");
    html += F(".result{display:none;text-align:center;padding:24px 16px;border-radius:14px;margin-top:20px;}");
    html += F(".result-ok{background:#f0fff4;border:2px solid #68d391;}");
    html += F(".result-err{background:#fff5f5;border:2px solid #fc8181;}");
    html += F(".result-icon{font-size:3em;margin-bottom:10px;}");
    html += F(".result-title{font-size:1.2em;font-weight:700;margin-bottom:6px;}");
    html += F(".result-ok .result-title{color:#276749;}");
    html += F(".result-err .result-title{color:#c53030;}");
    html += F(".result-sub{font-size:.88em;color:#718096;}");
    html += F(".countdown{font-size:1.3em;font-weight:700;color:#667eea;margin-top:8px;}");
    html += F(".btn-back{display:inline-block;margin-top:14px;padding:10px 24px;background:#e2e8f0;color:#4a5568;border:none;border-radius:10px;font-weight:700;cursor:pointer;font-size:.9em;text-decoration:none;}");
    html += F(".warning-box{background:#fffbeb;border:1.5px solid #fcd34d;border-radius:10px;padding:12px 16px;margin-bottom:20px;font-size:.83em;color:#92400e;line-height:1.6;}");
    html += F("</style></head><body><div class='container'>");

    // Header
    html += F("<div class='header'><div class='icon'>&#11014;</div>");
    html += F("<h1>Actualizar Firmware</h1>");
    html += F("<p class='subtitle'>Sube el archivo .bin compilado desde Arduino IDE</p></div>");

    // Info del dispositivo
    html += F("<div class='info-box'>");
    html += F("<div class='info-row'><span class='info-label'>Dispositivo</span><span class='info-val'>ESP32-C3 Super Mini</span></div>");
    html += F("<div class='info-row'><span class='info-label'>IP</span><span class='info-val'>");
    html += WiFi.localIP().toString();
    html += F("</span></div>");
    html += F("<div class='info-row'><span class='info-label'>Espacio libre</span><span class='info-val'>");
    html += String(ESP.getFreeSketchSpace() / 1024);
    html += F(" KB disponibles</span></div>");
    html += F("<div class='info-row'><span class='info-label'>Firmware actual</span><span class='info-val'>");
    html += String(ESP.getSketchSize() / 1024);
    html += F(" KB</span></div>");
    html += F("</div>");

    // Aviso
    html += F("<div class='warning-box'>&#9888; El timbre se reiniciar&aacute; autom&aacute;ticamente al terminar. ");
    html += F("No cierres esta p&aacute;gina durante la actualizaci&oacute;n.</div>");

    // Zona de arrastre / selecciÃÂ³n
    html += F("<div class='drop-zone' id='dropZone' onclick='document.getElementById(\"fileInput\").click()' ondragover='onDrag(event,true)' ondragleave='onDrag(event,false)' ondrop='onDrop(event)'>");
    html += F("<div class='dz-icon'>&#128193;</div>");
    html += F("<div class='dz-text'>Haz clic o arrastra el archivo .bin aqu&iacute;</div>");
    html += F("<div class='dz-hint'>Solo archivos .bin &mdash; usa el archivo principal (no .bootloader ni .merged)</div>");
    html += F("</div>");
    html += F("<input type='file' id='fileInput' accept='.bin' style='display:none' onchange='onFileSelect(this)'>");

    // Archivo seleccionado
    html += F("<div class='file-selected' id='fileSelected'>");
    html += F("<div class='file-icon'>&#128190;</div>");
    html += F("<div class='file-info'><div class='file-name' id='fileName'></div>");
    html += F("<div class='file-size' id='fileSize'></div>");
    html += F("<div id='fileStatus'></div></div></div>");

    // BotÃÂ³n subir
    html += F("<button class='btn-upload' id='btnUpload' disabled onclick='startUpload()'>&#11014; Subir Firmware</button>");

    // Progreso
    html += F("<div class='progress-wrap' id='progressWrap'>");
    html += F("<div class='progress-label'><span id='progressText'>Subiendo...</span><span id='progressPct'>0%</span></div>");
    html += F("<div class='progress-bar-bg'><div class='progress-bar' id='progressBar'></div></div></div>");

    // Resultado
    html += F("<div class='result result-ok' id='resultOk'>");
    html += F("<div class='result-icon'>&#10003;</div>");
    html += F("<div class='result-title'>&#161;Actualizaci&oacute;n exitosa!</div>");
    html += F("<div class='result-sub'>El timbre se reiniciar&aacute; en</div>");
    html += F("<div class='countdown' id='countdown'>5</div>");
    html += F("<div class='result-sub'>segundos</div></div>");

    html += F("<div class='result result-err' id='resultErr'>");
    html += F("<div class='result-icon'>&#10007;</div>");
    html += F("<div class='result-title'>Error en la actualizaci&oacute;n</div>");
    html += F("<div class='result-sub' id='errMsg'>Verifica el archivo e intenta de nuevo.</div>");
    html += F("<a href='/update' class='btn-back'>&#8592; Intentar de nuevo</a></div>");

    html += F("<a href='/' class='btn-back' id='btnBack'>&#8592; Volver al panel</a>");

    html += F("</div><script>");
    html += F("var selFile=null;");
    html += F("function fmt(b){if(b>1048576)return(b/1048576).toFixed(2)+' MB';return(b/1024).toFixed(1)+' KB';}");
    html += F("function onDrag(e,over){e.preventDefault();document.getElementById('dropZone').classList.toggle('drag',over);}");
    html += F("function onDrop(e){e.preventDefault();onDrag(e,false);var f=e.dataTransfer.files[0];if(f)setFile(f);}");
    html += F("function onFileSelect(i){if(i.files[0])setFile(i.files[0]);}");
    html += F("function setFile(f){");
    html += F("selFile=f;");
    html += F("document.getElementById('dropZone').style.display='none';");
    html += F("document.getElementById('fileSelected').classList.add('show');");
    html += F("document.getElementById('fileName').textContent=f.name;");
    html += F("document.getElementById('fileSize').textContent=fmt(f.size);");
    html += F("var st=document.getElementById('fileStatus');");
    html += F("var ok=f.name.endsWith('.bin')&&!f.name.includes('bootloader')&&!f.name.includes('merged')&&!f.name.includes('partitions');");
    html += F("st.className=ok?'file-ok':'file-warn';");
    html += F("st.textContent=ok?'&#10003; Archivo v&aacute;lido':'&#9888; Usa el archivo .bin principal (sin bootloader/merged)';");
    html += F("document.getElementById('btnUpload').disabled=!ok;}");
    html += F("function startUpload(){");
    html += F("if(!selFile)return;");
    html += F("document.getElementById('btnUpload').disabled=true;");
    html += F("document.getElementById('fileSelected').style.display='none';");
    html += F("document.getElementById('btnBack').style.display='none';");
    html += F("var pw=document.getElementById('progressWrap');pw.style.display='block';");
    html += F("var bar=document.getElementById('progressBar');");
    html += F("var pct=document.getElementById('progressPct');");
    html += F("var ptxt=document.getElementById('progressText');");
    html += F("var fd=new FormData();fd.append('firmware',selFile,selFile.name);");
    html += F("var xhr=new XMLHttpRequest();");
    html += F("xhr.open('POST','/do_update',true);");
    html += F("xhr.upload.onprogress=function(e){if(e.lengthComputable){var p=Math.round(e.loaded*100/e.total);bar.style.width=p+'%';pct.textContent=p+'%';ptxt.textContent=p<100?'Subiendo firmware...':'Instalando...';}};");
    html += F("xhr.onload=function(){");
    html += F("pw.style.display='none';");
    html += F("if(xhr.status===200){");
    html += F("document.getElementById('resultOk').style.display='block';");
    html += F("var n=5;var cd=document.getElementById('countdown');");
    html += F("var t=setInterval(function(){n--;cd.textContent=n;if(n<=0){clearInterval(t);window.location.href='/';}},1000);");
    html += F("}else{document.getElementById('resultErr').style.display='block';");
    html += F("document.getElementById('errMsg').textContent='Error '+xhr.status+': '+xhr.responseText;}};");
    html += F("xhr.onerror=function(){pw.style.display='none';document.getElementById('resultErr').style.display='block';};");
    html += F("xhr.send(fd);}");
    html += F("</script></body></html>");

    server.send(200, "text/html", html);
  });

  // Endpoint que recibe y aplica el firmware
  server.on("/do_update", HTTP_POST, []() {
    if (!isAuthenticated()) return;
    bool ok = !Update.hasError();
    server.send(ok ? 200 : 500, "text/plain", ok ? "OK" : Update.errorString());
    if (ok) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print(F("  ACTUALIZADO!  "));
      lcd.setCursor(0, 1);
      lcd.print(F("  Reiniciando   "));
      delay(1500);
      ESP.restart();
    } else {
      lcd.clear();
      mostrarPantallaPrincipal();
    }
  }, []() {
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
      Serial.println("OTA inicio: " + upload.filename);
      // Detener tareas que pueden interferir
      if (hTaskTelegram) { vTaskSuspend(hTaskTelegram); }
      if (hTaskInternet) { vTaskSuspend(hTaskInternet); }
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print(F("  ACTUALIZANDO  "));
      lcd.setCursor(0, 1);
      lcd.print(F("  No apagar!!   "));
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
        Serial.println("OTA error inicio: " + String(Update.errorString()));
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      esp_task_wdt_reset();  // evitar WDT durante escritura larga
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        Serial.println("OTA error escritura");
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) {
        Serial.println("OTA OK: " + String(upload.totalSize) + " bytes");
      } else {
        Serial.println("OTA error fin: " + String(Update.errorString()));
        if (hTaskTelegram) { vTaskResume(hTaskTelegram); }
        if (hTaskInternet) { vTaskResume(hTaskInternet); }
      }
    }
  });

  server.begin();
  Serial.println("Servidor web iniciado con editor visual y OTA.");
}

