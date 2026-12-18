#include <Arduino.h>
/*
  StufaMill - ESP32-WROOM
  Stufa: Mill Gen4 Panel. La Gen4 espone la stessa API locale della Gen3
  (/status, /control-status, /operation-mode, /set-temperature).
  Legge la temperatura del sensore IKEA TIMMERFLOTTE tramite l'hub DIRIGERA
  (API locale) e accende/spegne la stufa Mill (API locale Gen 3).

  Librerie richieste (Arduino IDE > Gestione librerie):
    - ArduinoJson (Benoit Blanchon) versione 7.x
    - PubSubClient (Nick O'Leary) versione 2.8
  Scheda: "ESP32 Dev Module" (pacchetto esp32 di Espressif, 3.x)
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <ArduinoOTA.h>
#include "mbedtls/sha256.h"
#include "mbedtls/base64.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_core_dump.h"
#include <LittleFS.h>
#include "nvs.h"
#include <Update.h>
// Build pubblica (firmware su GitHub): config senza segreti, che vengono letti dalla memoria dell'ESP32
#ifdef BUILD_PUBBLICA
#include "config_pubblico.h"
#else
#include "config.h"
#endif
#include "ca_aggiorna.h"
#include <time.h>
#include <functional>

// Versione del firmware: incrementala a ogni build caricata
#define FW_VERSION "2026.12.18-r19"

WebServer server(80);
Preferences prefs;

// ---------------------------------------------------------------- SEGRETI (memoria dell'ESP32, namespace "segreti")
// Se in config.h c'e' un valore non vuoto lo salva in memoria (solo se diverso); poi usa sempre quello in memoria.
// Una build compilata con i segreti vuoti continua quindi a funzionare con quelli gia' salvati.
#ifndef TUYA_CASA_ID
#define TUYA_CASA_IP  ""
#define TUYA_CASA_ID  ""
#define TUYA_CASA_KEY ""
#endif
String wifiSsid, wifiPass, tgToken, mqUser, mqPass, otaPass;
String tyIp, tyId, tyKey;      // misuratore di potenza della casa (Tuya): indirizzo, id e chiave locale
bool segretiMigrati = false;   // true se all'avvio almeno un valore di config.h e' stato salvato in memoria

void segretiCarica() {
  Preferences s;
  s.begin("segreti", false);
  auto uno = [&s](const char *chiave, const char *compilato, String &dest) {
    String salvato = s.isKey(chiave) ? s.getString(chiave, "") : "";
    if (strlen(compilato) && salvato != compilato) { s.putString(chiave, compilato); salvato = compilato; segretiMigrati = true; }
    dest = salvato;
  };
  uno("wifiSsid", WIFI_SSID, wifiSsid);
  uno("wifiPass", WIFI_PASSWORD, wifiPass);
  uno("tgToken", TELEGRAM_TOKEN, tgToken);
  uno("mqUser", MQTT_USER, mqUser);
  uno("mqPass", MQTT_PASS, mqPass);
  uno("otaPass", OTA_PASSWORD, otaPass);
  uno("tyIp", TUYA_CASA_IP, tyIp);
  uno("tyId", TUYA_CASA_ID, tyId);
  uno("tyKey", TUYA_CASA_KEY, tyKey);
  s.end();
}

String token;            // token DIRIGERA salvato in memoria
String sensorId;         // id del TIMMERFLOTTE
String sensorName;
const int MAX_SENS = 12;
String sensIds[MAX_SENS], sensNomi[MAX_SENS];
float sensTemp[MAX_SENS];
int nSens = 0;
// Modalita' come nell'app Mill: C = Comfort, S = Sonno, A = Assente
float tComfort = 20.0, tSonno = 18.0, tAssente = 18.0;

// Programma settimanale: 0 = Lun ... 6 = Dom. Fasce "HH:MM" + lettera, separate da spazi.
const char *GIORNI[7] = {"Lun", "Mar", "Mer", "Gio", "Ven", "Sab", "Dom"};
const char *PROG_FERIALE = "00:00S 06:30C 08:00A 17:30C 21:00S";
const char *PROG_FESTIVO = "00:00S 09:00A 17:00C 21:00S";
String prog[7];

// Sostituisci fino al prossimo cambio di fascia (non salvato)
char sostituisci = 0;
// Stufa spenta (da Sostituisci / "spegni"): resta spenta finche' non arriva un altro modo; solo protezione antigelo.
// Salvata in memoria: vale anche dopo un riavvio.
bool stufaSpenta = false;
// Limite di potenza della casa: stufa in pausa se la casa consuma troppo (misuratore Tuya)
bool limiteOn = true;           // funzione attiva (salvato)
int sogliaW = 3200, rientroW = 2800;   // salvati
bool inPausaLimite = false;     // pausa in corso per potenza
bool pausaLimiteAttiva() { return inPausaLimite && limiteOn; }
bool limRidottaOn = false;      // potenza della Mill ridotta per il limite
const int LIM_RIDOTTA = 50;     // potenza ridotta (%)
bool limiteLivello(int liv);
extern bool mqStatoCambiato;
String testoCasa();
int sostFascia = -1;

bool oraLocale(struct tm &t) { return getLocalTime(&t, 10); }

String hhmm(int minuti) {
  char b[6];
  snprintf(b, sizeof(b), "%02d:%02d", minuti / 60, minuti % 60);
  return String(b);
}

// "22:30" -> 1350, -1 se non valido
int leggiHHMM(const String &s) {
  if (s.length() < 5 || s[2] != ':') return -1;
  for (int i : {0, 1, 3, 4}) if (!isDigit(s[i])) return -1;
  int h = s.substring(0, 2).toInt(), m = s.substring(3, 5).toInt();
  if (h > 23 || m > 59) return -1;
  return h * 60 + m;
}

// Scorre le fasce di un giorno. Ritorna false se il testo non e' valido.
// Per ogni fascia chiama f(minutoInizio, lettera).
template <typename F> bool scorriFasce(const String &s, F f) {
  int i = 0, n = 0, len = s.length();
  while (i < len) {
    char c = s[i];
    if (c == ' ' || c == ',') { i++; continue; }
    if (i + 6 > len) return false;
    int m = leggiHHMM(s.substring(i, i + 5));
    char l = s[i + 5];
    if (m < 0 || (l != 'C' && l != 'S' && l != 'A')) return false;
    if (i + 6 < len && s[i + 6] != ' ' && s[i + 6] != ',') return false;
    f(m, l);
    n++;
    i += 6;
  }
  return n > 0;
}

bool progValido(const String &s) { return scorriFasce(s, [](int, char) {}); }

float tempModo(char m) { return m == 'S' ? tSonno : m == 'A' ? tAssente : tComfort; }
const char *nomeModo(char m) { return m == 'S' ? "Sonno" : m == 'A' ? "Assente" : "Comfort"; }

// Modalita' in vigore nel giorno g al minuto min (cerca all'indietro fino a 7 giorni).
char modoProgramma(int g, int min, int &fascia, int profondita = 0) {
  char modo = 0; int inizio = -1;
  scorriFasce(prog[g], [&](int m, char l) {
    if (m <= min && m >= inizio) { inizio = m; modo = l; }
  });
  if (modo) { fascia = g * 1440 + inizio; return modo; }
  if (profondita >= 7) { fascia = -1; return 'C'; }
  return modoProgramma((g + 6) % 7, 24 * 60, fascia, profondita + 1);
}

// Modalita' attuale (programma o sostituzione). fascia = id della fascia in corso.
char modoAttuale(int *fasciaOut = nullptr) {
  struct tm t;
  int fascia = -1;
  char modo = 'C';
  if (oraLocale(t)) {
    int g = (t.tm_wday + 6) % 7;
    modo = modoProgramma(g, t.tm_hour * 60 + t.tm_min, fascia);
    if (sostituisci) {
      if (fascia == sostFascia) modo = sostituisci;
      else sostituisci = 0;   // e' iniziata un'altra fascia: torna al programma
    }
  } else if (sostituisci) {
    modo = sostituisci;
  }
  if (fasciaOut) *fasciaOut = fascia;
  return modo;
}

float targetAttuale() { return tempModo(modoAttuale()); }

// Sostituisci come nell'app Mill: 'C','S','A' fino al prossimo cambio di fascia, 0 = segui il programma
void impostaSost(char m) {
  if (m == 'C' || m == 'S' || m == 'A') {
    int fascia; sostituisci = 0; modoAttuale(&fascia);
    sostituisci = m; sostFascia = fascia;
  } else {
    sostituisci = 0;
  }
}

// Prossimo cambio di fascia, es. "Sonno alle 21:00" o "Comfort Mer alle 06:30"
String prossimoCambio() {
  struct tm t;
  if (!oraLocale(t)) return "";
  int oggi = (t.tm_wday + 6) % 7, adesso = t.tm_hour * 60 + t.tm_min;
  char prec = modoAttuale();   // fasce consecutive con la stessa modalita' non sono un cambio
  for (int d = 0; d < 8; d++) {
    int g = (oggi + d) % 7, ultimo = d == 0 ? adesso : -1;
    while (true) {
      int migliore = 99999; char l0 = 0;
      scorriFasce(prog[g], [&](int m, char l) { if (m > ultimo && m < migliore) { migliore = m; l0 = l; } });
      if (!l0) break;
      if (l0 != prec) return String(nomeModo(l0)) + (d == 0 ? "" : d == 1 ? " domani" : String(" ") + GIORNI[g]) + " alle " + hhmm(migliore);
      ultimo = migliore;
    }
  }
  return "";
}
bool attivo = true;      // controllo automatico acceso/spento

float tempStanza = NAN;
float umidita = NAN;
unsigned long ultimaLettura = 0;   // millis() dell'ultima lettura riuscita
unsigned long ultimoPoll = 0;
unsigned long ultimoInvioMill = 0;
enum StatoStufa { SCONOSCIUTO, RISCALDA, RIPOSO, SICURA, MANUALE, FINESTRA };
StatoStufa stato = SCONOSCIUTO;
String ultimoErrore;     // testo dell'ultimo errore mostrato in pagina
String erroreParte;      // "DIRIGERA", "Mill", "Telegram", "Programma"
String erroreOra;        // quando e' avvenuto
unsigned long erroreMs = 0;  // millis() dell'ultimo errore (per la diagnostica)

bool oraLocale(struct tm &t);
String oraAdesso() {
  struct tm t;
  if (oraLocale(t)) {
    char b[24];
    snprintf(b, sizeof(b), "%02d/%02d %02d:%02d:%02d", t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min, t.tm_sec);
    return String(b);
  }
  return String(millis() / 1000) + " s dall'avvio";
}

// Registra un errore. mantieniOra = true: se l'errore in pagina e' gia' della stessa parte, aggiorna solo il testo.
void segnalaErrore(const char *parte, const String &testo, bool mantieniOra = false) {
  if (!(mantieniOra && erroreParte == parte && ultimoErrore.length())) { erroreOra = oraAdesso(); erroreMs = millis(); }
  ultimoErrore = testo;
  erroreParte = parte;
  Serial.printf("[ERR %s] %s\n", parte, testo.c_str());
}

// Una chiamata a questa parte e' andata bene: cancella l'errore se era suo.
void erroreRisolto(const char *parte) {
  if (ultimoErrore.length() && erroreParte == parte) {
    Serial.printf("[OK %s] errore risolto\n", parte);
    ultimoErrore = ""; erroreParte = ""; erroreOra = "";
  }
}

// ---------------------------------------------------------------- ANTIGELO, AVVIO ANTICIPATO, FINESTRA, CONSUMI
float antigelo = 7.0;          // obiettivo con la stufa spenta o in pausa per potenza
bool anticipoOn = true;        // avvio anticipato
bool finestraOn = true;        // rilevamento finestra aperta
float allarmeMin = 15.0;       // avviso Telegram sotto questa temperatura
float prezzo = 0.33;           // euro per kWh
bool esitoOk = true;           // esito dell'ultimo comando di impostazione
bool comandoDaMqtt = false;    // il comando in esecuzione arriva da MQTT (es. automazione del telefono)

// Data di oggi "AAAA-MM-GG", "" se l'ora non e' sincronizzata
String oggiISO() {
  struct tm t;
  if (!oraLocale(t)) return "";
  char b[12];
  snprintf(b, sizeof(b), "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  return String(b);
}

// "2026-12-27" -> "27/12/2026"
String dataIt(const String &d) { return d.length() == 10 ? d.substring(8) + "/" + d.substring(5, 7) + "/" + d.substring(0, 4) : d; }

// Velocita' di riscaldamento della stanza (°C/ora): media degli ultimi riscaldamenti continui >= 20 minuti
float velocita = 1.0;
const int VEL_N = 5;
float velCampioni[VEL_N];
int velN = 0;
unsigned long riscInizio = 0;  // millis() di inizio del riscaldamento in corso
float riscT0 = NAN;            // temperatura stanza a inizio riscaldamento

void velocitaAggiungi(float v) {
  v = constrain(v, 0.3f, 5.0f);
  if (velN == VEL_N) { memmove(velCampioni, velCampioni + 1, sizeof(float) * (VEL_N - 1)); velN--; }
  velCampioni[velN++] = v;
  float s = 0;
  for (int i = 0; i < velN; i++) s += velCampioni[i];
  velocita = s / velN;
  prefs.putBytes("velS3", velCampioni, sizeof(float) * velN);
}

// Avvio anticipato: usa gia' la temperatura della prossima fascia se serve tempo per raggiungerla
bool anticipoInCorso = false;
long anticipoId = -1;          // fascia futura (giorno*1440 + minuto) per cui e' iniziato
char anticipoModo = 0;
int anticipoOra = 0;           // minuto del giorno in cui inizia quella fascia

// Prossima fascia con modalita' diversa da quella del programma in vigore.
bool prossimaDiversa(char &attuale, int &minutiMancanti, char &modo, long &id, int &oraInizio) {
  struct tm t;
  if (!oraLocale(t)) return false;
  int oggi = (t.tm_wday + 6) % 7, adesso = t.tm_hour * 60 + t.tm_min, f;
  attuale = modoProgramma(oggi, adesso, f);
  for (int d = 0; d < 8; d++) {
    int g = (oggi + d) % 7, ultimo = d == 0 ? adesso : -1;
    while (true) {
      int migliore = 99999; char l0 = 0;
      scorriFasce(prog[g], [&](int m, char l) { if (m > ultimo && m < migliore) { migliore = m; l0 = l; } });
      if (!l0) break;
      if (l0 != attuale) {
        minutiMancanti = d * 1440 + migliore - adesso;
        modo = l0; id = g * 1440L + migliore; oraInizio = migliore;
        return true;
      }
      ultimo = migliore;
    }
  }
  return false;
}

void aggiornaAnticipo() {
  modoAttuale();   // chiude la sostituzione se e' cambiata la fascia
  char att = 0, m = 0; int mm = 0, ora = 0; long id = -1;
  bool possibile = anticipoOn && attivo && !stufaSpenta && !pausaLimiteAttiva() && !sostituisci && prossimaDiversa(att, mm, m, id, ora) &&
                   tempModo(m) > tempModo(att);
  bool prima = anticipoInCorso;
  if (!possibile) { anticipoInCorso = false; anticipoId = -1; }
  else if (anticipoId == id) anticipoInCorso = true;   // gia' iniziato: resta fino al cambio di fascia
  else {
    float diff = tempModo(m) - tempStanza;
    // la velocita' e' misurata fino a 0,3 °C dall'obiettivo: 20 minuti in piu' per l'ultimo tratto, dove il PID rallenta
    float minuti = isnan(diff) ? -1 : min(120.0f, 20.0f + diff / velocita * 60.0f);
    if (diff > 0 && mm <= minuti) { anticipoInCorso = true; anticipoId = id; anticipoModo = m; anticipoOra = ora; }
    else anticipoInCorso = false;
  }
  if (prima != anticipoInCorso)
    Serial.printf("[ANTICIPO] %s\n", anticipoInCorso ? (String(nomeModo(anticipoModo)) + " alle " + hhmm(anticipoOra)).c_str() : "terminato");
}

// Obiettivo effettivo: spenta (antigelo) > pausa per potenza > avvio anticipato > programma/sostituzione
float obiettivo() {
  if (stufaSpenta) return antigelo;   // spenta: scalda solo se la stanza scende sotto l'antigelo
  if (pausaLimiteAttiva()) return antigelo;   // casa oltre il limite di potenza: pausa (resta l'antigelo)
  if (anticipoInCorso) return tempModo(anticipoModo);
  return targetAttuale();
}

// Finestra aperta: pausa di 20 minuti se la stanza perde >= 1 °C in 10 minuti
bool finestraAttiva = false;
unsigned long finestraInizio = 0;
const unsigned long FINESTRA_MS = 20 * 60000UL;
float letture[11];             // letture al minuto (NAN = mancante), le ultime 11
int lettureIdx = 0;

// Consumi stimati dalla potenza della Mill
float potenzaMill = 0;         // current_power (W)
int segnaleMill = -1;          // control_signal (%), -1 se manca
bool millAccesa = false;       // switched_on
float potenzaUtile = 0;        // potenza contata in questo momento (W)
float millTemp = NAN;          // temperatura misurata dalla Mill (termometro di riserva)
unsigned long millTempMs = 0;
bool tempRiserva = false;      // true se il controllo usa la temperatura della Mill
float spInviato = NAN;         // ultimo obiettivo inviato alla Mill
unsigned long millUltimoOk = 0, millUltimaMisura = 0, dgUltimoOk = 0;
double millStimaWh = 0;   // Wh stimati dall'avvio con la Mill che non risponde (r19)
double whOggi = 0, whIeri = 0;
long eGiorno = 0;              // giorno a cui si riferisce whOggi

void consumiSalva() {
  prefs.putDouble("eOggi", whOggi);
  prefs.putDouble("eIeri", whIeri);
  prefs.putLong("eGiorno", eGiorno);
}

// ---------------------------------------------------------------- DIRIGERA
String base64url(const uint8_t *data, size_t len) {
  unsigned char out[64]; size_t olen = 0;
  mbedtls_base64_encode(out, sizeof(out), &olen, data, len);
  String s((char *)out, olen);
  s.replace("+", "-"); s.replace("/", "_"); s.replace("=", "");
  return s;
}

String dirigeraUrl(const String &path) {
  return String("https://") + DIRIGERA_IP + ":8443/v1" + path;
}

// Un solo client TLS per l'hub (certificato autofirmato), riusato a ogni chiamata.
// E' un oggetto creato in memoria: dopo un errore di rete viene distrutto e ricreato, perche' un handshake
// interrotto (es. dopo un calo del Wi-Fi) puo' lasciare il client in uno stato che non alloca piu' memoria.
WiFiClientSecure *dgClientP = nullptr;
#define dgClient (*dgClientP)
void dgRicrea() {
  if (dgClientP) { dgClientP->stop(); delete dgClientP; }
  dgClientP = new WiFiClientSecure();
  dgClientP->setInsecure();             // l'hub usa un certificato autofirmato
  dgClientP->setHandshakeTimeout(8);    // secondi
}

bool dgDaRicreare = false;   // il client va ricreato: lo fa dgBegin, quando nessun HTTPClient lo usa piu'
void dgBegin(HTTPClient &http, const String &path) {
  if (dgDaRicreare || !dgClientP) { dgDaRicreare = false; dgRicrea(); }
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  http.begin(dgClient, dirigeraUrl(path));
}

// Dopo un errore di rete chiude la connessione: la prossima chiamata ne apre una nuova.
void dgReset(int rc) { if (rc <= 0) dgClient.stop(); }

// Statistiche degli errori DIRIGERA (per la diagnostica). Si azzerano a mezzanotte.
unsigned long dgErrOggi = 0, dgPerseOggi = 0;   // tentativi falliti / letture perse dopo 3 tentativi
String dgUltimoErr;                              // ultimo errore con codice, memoria e ora
int dgGiorno = -1;
void dgAzzeraSeNuovoGiorno() {
  struct tm t;
  if (oraLocale(t) && t.tm_yday != dgGiorno) { if (dgGiorno >= 0) { dgErrOggi = 0; dgPerseOggi = 0; } dgGiorno = t.tm_yday; }
}
void dgRegistraErrore(const String &cosa) {
  dgAzzeraSeNuovoGiorno();
  dgErrOggi++;
  dgUltimoErr = cosa + " (memoria " + String(ESP.getFreeHeap()) + ", blocco " + String(ESP.getMaxAllocHeap()) + ", " + oraAdesso() + ")";
  Serial.printf("[DG] %s\n", dgUltimoErr.c_str());
}
void tgReset();
// Prima di aprire una nuova connessione all'hub: se la memoria e' poca chiude Telegram (si ricollega da solo),
// cosi' la lettura del termometro ha la precedenza.
void dgPreparaMemoria() {
  if (!dgClient.connected() && ESP.getMaxAllocHeap() < 60000) { tgReset(); Serial.println("[DG] memoria bassa: chiuso Telegram"); }
}

// Abbinamento: genera il codice, poi chiede di premere il tasto sull'hub.
bool abbinaDirigera() {
  const char *alfabeto = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  String verifier;
  for (int i = 0; i < 128; i++) verifier += alfabeto[esp_random() % 66];
  uint8_t hash[32];
  mbedtls_sha256((const unsigned char *)verifier.c_str(), verifier.length(), hash, 0);
  String challenge = base64url(hash, 32);

  HTTPClient http;
  dgBegin(http, "/oauth/authorize?audience=homesmart.local&response_type=code&code_challenge=" +
                    challenge + "&code_challenge_method=S256");
  int rc = http.GET();
  if (rc != 200) { segnalaErrore("DIRIGERA", "DIRIGERA authorize HTTP " + String(rc)); http.end(); dgReset(rc); return false; }
  JsonDocument doc; deserializeJson(doc, http.getString()); http.end();
  String code = doc["code"] | "";
  if (code.isEmpty()) { segnalaErrore("DIRIGERA", "nessun codice dall'hub"); return false; }

  Serial.println(">>> PREMI ORA IL PULSANTE SUL RETRO DEL DIRIGERA (60 secondi) <<<");
  for (int i = 0; i < 30; i++) {
    delay(2000);
    HTTPClient t;
    dgBegin(t, "/oauth/token");
    t.addHeader("Content-Type", "application/x-www-form-urlencoded");
    String body = "code=" + code + "&name=esp32-stufa&grant_type=authorization_code&code_verifier=" + verifier;
    int r = t.POST(body);
    if (r == 200) {
      JsonDocument d; deserializeJson(d, t.getString()); t.end();
      token = d["access_token"] | "";
      if (token.length()) {
        prefs.putString("token", token);
        erroreRisolto("DIRIGERA");
        Serial.println("Abbinamento riuscito.");
        return true;
      }
    }
    t.end();
    dgReset(r);
  }
  segnalaErrore("DIRIGERA", "tasto dell'hub non premuto in tempo");
  return false;
}

// Cerca il sensore di temperatura nell'elenco dispositivi.
bool trovaSensore() {
  dgPreparaMemoria();
  HTTPClient http; http.useHTTP10(true);   // risposta grande: letta a flusso
  dgBegin(http, "/devices");
  http.addHeader("Authorization", "Bearer " + token);
  int rc = http.GET();
  if (rc != 200) { segnalaErrore("DIRIGERA", "DIRIGERA devices HTTP " + String(rc)); http.end(); dgReset(rc); return false; }

  JsonDocument filtro;
  filtro[0]["id"] = true;
  filtro[0]["attributes"]["customName"] = true;
  filtro[0]["attributes"]["currentTemperature"] = true;
  filtro[0]["room"]["name"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filtro));
  http.end();
  if (e) { segnalaErrore("DIRIGERA", String("JSON devices: ") + e.c_str()); return false; }

  nSens = 0;
  bool sceltoPresente = false;
  for (JsonObject d : doc.as<JsonArray>()) {
    if (d["attributes"]["currentTemperature"].isNull() || nSens >= MAX_SENS) continue;
    String nome = d["attributes"]["customName"] | "";
    String stanza = d["room"]["name"] | "";
    if (stanza.length()) nome += " (" + stanza + ")";
    sensIds[nSens] = d["id"].as<String>();
    sensNomi[nSens] = nome;
    sensTemp[nSens] = d["attributes"]["currentTemperature"].as<float>();
    if (sensIds[nSens] == sensorId) { sceltoPresente = true; sensorName = nome; }
    nSens++;
  }
  if (nSens == 0) { segnalaErrore("DIRIGERA", "nessun termometro trovato sull'hub"); return false; }
  dgUltimoOk = millis();
  erroreRisolto("DIRIGERA");
  if (!sceltoPresente) {
    int scelto = 0;
    for (int i = 0; i < nSens; i++)
      if (String(SENSOR_NAME).length() && sensNomi[i].startsWith(SENSOR_NAME)) { scelto = i; break; }
    sensorId = sensIds[scelto];
    sensorName = sensNomi[scelto];
    prefs.putString("sensor", sensorId);
  }
  Serial.printf("Termometri trovati: %d, in uso: %s\n", nSens, sensorName.c_str());
  return true;
}

bool leggiTemperatura() {
  dgPreparaMemoria();
  HTTPClient http; http.useHTTP10(true);
  dgBegin(http, "/devices/" + sensorId);
  http.addHeader("Authorization", "Bearer " + token);
  unsigned long t0 = millis();
  int rc = http.GET();
  if (rc == 401) { token = ""; prefs.remove("token"); segnalaErrore("DIRIGERA", "token DIRIGERA rifiutato, rifai l'abbinamento"); http.end(); return false; }
  if (rc == 404) { sensorId = ""; prefs.remove("sensor"); http.end(); return false; }
  if (rc != 200) {
    char tls[64] = "";
    if (rc <= 0) dgClient.lastError(tls, sizeof(tls));
    dgRegistraErrore("HTTP " + String(rc) + " " + (rc <= 0 ? http.errorToString(rc) : String()) +
                     (tls[0] ? String(" TLS: ") + tls : String()) + " dopo " + String(millis() - t0) + " ms");
    segnalaErrore("DIRIGERA", "DIRIGERA sensore HTTP " + String(rc)); http.end();
    // errore di rete: client nuovo per il prossimo tentativo. Non qui: l'HTTPClient locale tiene ancora il puntatore
    // al client e lo usa nel distruttore (r16: panic alle 23:05 del 17/12 per questo).
    if (rc <= 0) dgDaRicreare = true;
    return false;
  }

  JsonDocument filtro;
  filtro["attributes"]["customName"] = true;
  filtro["attributes"]["currentTemperature"] = true;
  filtro["attributes"]["currentRH"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filtro));
  http.end();
  if (e || doc["attributes"]["currentTemperature"].isNull()) {
    dgRegistraErrore(String("risposta non valida: ") + (e ? e.c_str() : "manca la temperatura"));
    dgClient.stop();
    segnalaErrore("DIRIGERA", "lettura temperatura non valida"); return false;
  }
  tempStanza = doc["attributes"]["currentTemperature"].as<float>();
  umidita = doc["attributes"]["currentRH"] | NAN;
  ultimaLettura = millis();
  dgUltimoOk = millis();
  erroreRisolto("DIRIGERA");
  return true;
}

// ---------------------------------------------------------------- MILL
unsigned long millVistaMs = 0;      // ultima risposta vera della Mill (0 = mai dall'avvio)
unsigned long millSaltaDa = 0;      // ultimo collegamento fallito
// Con la Mill assente da 3 minuti, dopo un fallimento si aspetta 15 s: ogni tentativo blocca il programma 3-5 s
bool millDaSaltare() {
  bool assente = millis() - millVistaMs > 180000UL;
  return assente && millSaltaDa && millis() - millSaltaDa < 15000UL;
}
void millEsito(int rc) {
  if (rc > 0) { millSaltaDa = 0; if (rc == 200) millVistaMs = millis(); }
  else { millSaltaDa = millis(); if (!millSaltaDa) millSaltaDa = 1; }
}

bool millPost(const char *path, const String &json) {
  if (millDaSaltare()) return false;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  http.begin(String("http://") + MILL_IP + path);
  http.addHeader("Content-Type", "application/json");
  int rc = http.POST(json);
  millEsito(rc);
  String risposta = rc > 0 ? http.getString() : "";
  http.end();
  // la stufa risponde {"status":"ok"} quando accetta il comando
  if (rc != 200 || risposta.indexOf("\"ok\"") < 0) {
    segnalaErrore("Mill", String("Mill ") + path + " HTTP " + rc + " " + risposta);
    return false;
  }
  millUltimoOk = millis();
  erroreRisolto("Mill");
  return true;
}

// Legge potenza e segnale di controllo della Mill (GET /control-status)
bool millLeggiStato() {
  if (millDaSaltare()) return false;
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(4000);
  http.begin(String("http://") + MILL_IP + "/control-status");
  int rc = http.GET();
  millEsito(rc);
  String risposta = rc == 200 ? http.getString() : "";
  http.end();
  if (rc != 200) { segnalaErrore("Mill", "Mill control-status HTTP " + String(rc), true); return false; }
  JsonDocument filtro;
  filtro["current_power"] = true;
  filtro["control_signal"] = true;
  filtro["switched_on"] = true;
  filtro["ambient_temperature"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, risposta, DeserializationOption::Filter(filtro))) { segnalaErrore("Mill", "control-status non valido", true); return false; }
  potenzaMill = doc["current_power"] | 0.0f;
  segnaleMill = doc["control_signal"].isNull() ? -1 : doc["control_signal"].as<int>();
  millAccesa = doc["switched_on"] | false;
  float ta = doc["ambient_temperature"] | NAN;   // gia' corretta dalla calibrazione della Mill
  if (!isnan(ta) && ta > -20 && ta < 50) { millTemp = ta; millTempMs = millis(); }
  millUltimoOk = millis();
  erroreRisolto("Mill");
  return true;
}

bool millImposta(float sp) {
  if (!millPost("/operation-mode", "{\"mode\":\"Control individually\"}")) return false;
  return millPost("/set-temperature", "{\"type\":\"Normal\",\"value\":" + String(sp, 1) + "}");
}

// GET di una pagina piccola della Mill dentro un buffer fisso (niente String grandi)
bool millGet(const char *path, JsonDocument &doc) {
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(4000);
  char url[64];
  snprintf(url, sizeof(url), "http://%s%s", MILL_IP, path);
  http.begin(url);
  int rc = http.GET();
  bool ok = rc == 200 && !deserializeJson(doc, http.getStream());
  http.end();
  return ok;
}

// Funzioni extra della Mill: potenza massima (%), finestra aperta interna
int potNormale = 90;        // potenza massima "normale" della Mill (%), salvata
int millPotPct = -1;        // potenza massima impostata ora sulla Mill (%)
bool millConfigOk = false;  // configurazione iniziale letta

bool millPotenza(int pct) {
  char b[40]; snprintf(b, sizeof(b), "{\"limited_heating_power\":%d}", pct);
  if (!millPost("/limited-heating-power", b)) return false;
  millPotPct = pct; return true;
}
// All'avvio (e finche' non riesce): legge la potenza massima, spegne la finestra aperta interna della Mill
// (la rileva gia' l'ESP32 con il termometro della stanza: due rilevamenti farebbero pause doppie).
bool limRidotta();
bool millApplicaPotenza();
void millConfigura() {
  if (millConfigOk) return;
  JsonDocument d;
  if (!millGet("/limited-heating-power", d)) return;
  int p = d["limited_heating_power"] | -1;
  if (p < 10 || p > 100) return;
  millPotPct = p;
  if (!prefs.isKey("potNorm")) { potNormale = p; prefs.putInt("potNorm", p); }
  else millApplicaPotenza();   // es. riavvio durante una riduzione
  d.clear();
  if (millGet("/open-window", d) && (d["enabled"] | false)) {
    d.remove("status"); d.remove("active_now");
    d["enabled"] = false;
    String b; serializeJson(d, b);
    if (millPost("/open-window", b)) Serial.println("[MILL] finestra aperta interna disattivata");
  }
  millConfigOk = true;
}

// Stima della velocita' di riscaldamento: solo salite vere. Una salita comincia quando la stufa scalda e alla stanza
// mancano almeno 0,6 °C, e finisce a 0,3 °C dall'obiettivo (tratto a piena potenza): il mantenimento col PID non conta.
// La durata comprende anche i primi minuti, mentre la stufa si scalda.
// Chiamata ogni minuto da campiona(). Vale se la stanza e' salita di almeno 0,3 °C in almeno 15 minuti.
void velocitaMisura(bool valida, float t, float ob) {
  static float ob0 = NAN;
  if (riscInizio && (!valida || fabsf(ob - ob0) >= 0.3f)) { riscInizio = 0; return; }   // interrotta: si scarta
  if (!valida) return;
  if (!riscInizio) {
    if (ob - t >= 0.6f) { riscInizio = millis(); if (!riscInizio) riscInizio = 1; riscT0 = t; ob0 = ob; }
    return;
  }
  unsigned long durata = millis() - riscInizio;
  if (t < ob - 0.3f && durata < 4UL * 3600000UL) return;
  if (t - riscT0 >= 0.3f && durata >= 15 * 60000UL) {
    float v = (t - riscT0) / (durata / 3600000.0f);
    velocitaAggiungi(v);
    Serial.printf("[VELOCITA] %.2f °C/h in %lu min, media %.2f °C/h\n", v, durata / 60000UL, velocita);
  }
  riscInizio = 0;
}
void applica(StatoStufa nuovo) {
  // Invia solo se cambia lo stato, oppure ogni 10 minuti per sicurezza
  float sp = (nuovo == RIPOSO || nuovo == FINESTRA) ? MILL_SP_RIPOSO : obiettivo();
  if (nuovo == RISCALDA) {
    // per scaldare non si manda piu' 30 °C ma l'obiettivo + 2 °C (piu' l'eventuale differenza tra il sensore della
    // Mill e il termometro della stanza, al massimo +5 °C e mai oltre 26 °C): se l'ESP32 si fermasse mentre scalda,
    // la Mill con il suo regolatore si fermerebbe da sola poco sopra l'obiettivo.
    float ob = sp, diff = 0;
    if (!tempRiserva && !isnan(millTemp) && !isnan(tempStanza) && millis() - millTempMs < 180000UL) diff = millTemp - tempStanza;
    sp = ob + 2.0f + (diff > 0 ? diff : 0);
    sp = min(sp, min(ob + 5.0f, 26.0f));
    sp = roundf(sp * 2) / 2;   // passi di mezzo grado: meno invii
  }
  bool spCambiato = isnan(spInviato) || fabsf(sp - spInviato) >= 0.5f;
  if (nuovo == stato && !spCambiato && millis() - ultimoInvioMill < 600000UL) return;
  if (millImposta(sp)) {
    stato = nuovo; ultimoInvioMill = millis(); spInviato = sp;
  }
}

// ---------------------------------------------------------------- PID (potenza della Mill dosata sul termometro della stanza)
// Uscita 0-100 % = Kp*errore + integrale + derivata (sulla misura, ultimi 10 minuti).
// Sotto il 20 % (o stanza oltre l'obiettivo di 0,5 °C) la stufa va in pausa; altrimenti scalda con la potenza
// arrotondata al 10 %, cambiata al massimo ogni 3 minuti. Il limite dei consumi fa da tetto (ha la precedenza).
const float PID_KP = 80.0f;        // % per °C
const float PID_KI = 80.0f / 1800; // % per °C al secondo (tempo integrale 30 minuti)
const float PID_KD = 36000.0f;     // % per (°C/s): 0,1 °C in 10 minuti = 6 %
bool pidOn = true;                 // salvato
bool pidUsato = false;             // true se il PID sta regolando adesso
float pidTenuta18 = 45.0f;         // potenza che basta a mantenere 18 °C (%), imparata e salvata
const float PID_TEN_GRADO = 25.0f; // in piu' (%) per ogni grado di obiettivo sopra i 18 °C
float pidTenuta = 45.0f;           // potenza di mantenimento per l'obiettivo attuale
float pidI = 45.0f;                // integrale (riparte da pidTenuta a ogni cambio di obiettivo)
float tenutaPer(float ob) { return constrain(pidTenuta18 + PID_TEN_GRADO * (ob - 18.0f), 20.0f, 100.0f); }
float pidOb = NAN;                 // obiettivo del giro precedente
float pidUscita = NAN, pidErr = NAN;
int pidPct = -1;                   // potenza decisa dal PID: 0 = pausa, 20-100 = scalda, -1 = mai calcolata
unsigned long pidUltimo = 0, pidCambio = 0;
float pidT[11]; unsigned long pidTMs[11]; int pidTN = 0;   // misure per la derivata

int potenzaVoluta() {
  int p = potNormale;
  if (pidOn && pidUsato && pidPct >= 20) p = min(p, pidPct);
  if (limRidottaOn) p = min(p, LIM_RIDOTTA);
  return max(p, 10);
}
// Porta la potenza massima della Mill al valore voluto (se e' cambiato). Dopo un errore riprova tra 30 s.
bool millApplicaPotenza() {
  int p = potenzaVoluta();
  if (p == millPotPct) return true;
  static unsigned long fallitoAlle = 0;
  if (fallitoAlle && millis() - fallitoAlle < 30000UL) return false;
  if (!millPotenza(p)) { fallitoAlle = millis(); if (!fallitoAlle) fallitoAlle = 1; return false; }
  fallitoAlle = 0;
  Serial.printf("[MILL] potenza massima %d %%\n", p);
  return true;
}

void applica(StatoStufa nuovo);
void pidPasso(float t, float ob) {
  unsigned long ora = millis();
  float dt = pidUltimo ? (ora - pidUltimo) / 1000.0f : 60.0f;
  if (dt > 300) dt = 300;
  if (dt < 1) return;   // chiamate ravvicinate (nuovi tentativi di lettura): niente
  pidUltimo = ora;
  // derivata sulla misura: pendenza sugli ultimi ~10 minuti
  if (pidTN == 11) { memmove(pidT, pidT + 1, 10 * sizeof(float)); memmove(pidTMs, pidTMs + 1, 10 * sizeof(unsigned long)); pidTN = 10; }
  pidT[pidTN] = t; pidTMs[pidTN] = ora; pidTN++;
  float pend = 0;
  if (pidTN >= 3 && pidTMs[pidTN - 1] > pidTMs[0]) pend = (pidT[pidTN - 1] - pidT[0]) / ((pidTMs[pidTN - 1] - pidTMs[0]) / 1000.0f);
  float e = ob - t;
  // nuovo obiettivo (cambio di fascia) o primo giro: l'integrale riparte dalla potenza di mantenimento
  pidTenuta = tenutaPer(ob);
  if (isnan(pidOb) || fabsf(ob - pidOb) >= 0.3f) pidI = pidTenuta;
  pidOb = ob;
  float p = PID_KP * e, d = -PID_KD * pend;
  float u = p + pidI + d;
  // L'integrale resta fermo se la Mill non risponde (la potenza calcolata non arriva alla stufa) o con l'uscita al limite.
  // Salita (da 0,5 °C sotto l'obiettivo fino a 0,3): piena potenza e integrale fermo, cosi' la potenza cala appena si arriva.
  // Sopra l'obiettivo, finche' supera la potenza di mantenimento, si scarica 3 volte piu' in fretta; poi, mentre la stanza
  // scende verso un obiettivo piu' basso, resta fermo (altrimenti la stufa ripartirebbe tardi).
  bool millRisponde = millVistaMs && millis() - millVistaMs < 180000UL;
  static bool salita = false;
  salita = e >= 0.5f || (salita && e > 0.3f);
  float passo = salita ? 0 : PID_KI * e * dt;
  if (e < 0 && pidI > pidTenuta) passo = max(passo * 3, pidTenuta - pidI);
  else if (e < 0 && pend < -0.15f / 3600) passo = 0;
  if (millRisponde && !((u >= 100 && e > 0) || (u <= 0 && e < 0))) pidI = constrain(pidI + passo, 0.0f, 100.0f);
  // stanza ferma sull'obiettivo: impara lentamente (circa 100 minuti) la potenza di mantenimento
  if (millRisponde && !limRidottaOn && fabsf(e) < 0.15f && fabsf(pend) < 0.15f / 3600 && u > 20 && u < 100)
    pidTenuta18 = constrain(pidTenuta18 + (pidI - pidTenuta) * min(dt / 6000.0f, 0.05f), 5.0f, 90.0f);
  u = salita ? 100.0f : constrain(p + pidI + d, 0.0f, 100.0f);
  pidUscita = u; pidErr = e;
  int voluto = u < 20 ? 0 : min(100, (int)lroundf(u / 10) * 10);
  bool troppoCaldo = t > ob + 0.5f;
  if (troppoCaldo) voluto = 0;
  // cambi al massimo ogni 3 minuti e di almeno 10 %; subito se la stanza e' troppo calda o al primo calcolo
  if (voluto != pidPct && (pidPct < 0 || (troppoCaldo && voluto == 0) || (abs(voluto - pidPct) >= 10 && ora - pidCambio >= 180000UL))) {
    Serial.printf("[PID] t %.1f ob %.1f e %.2f P %.0f I %.0f D %.0f -> %d %%\n", t, ob, e, p, pidI, d, voluto);
    pidPct = voluto; pidCambio = ora; mqStatoCambiato = true;
  }
  pidUsato = true;
  if (pidPct >= 20) { millApplicaPotenza(); applica(RISCALDA); }
  else { applica(RIPOSO); }
}

String pidJson() {
  char b[160];
  snprintf(b, sizeof(b), "{\"attivo\":%d,\"in_uso\":%d,\"potenza_pct\":%d,\"uscita\":%.0f,\"errore\":%.2f,\"integrale\":%.0f,\"tenuta\":%.0f}",
           pidOn ? 1 : 0, pidUsato ? 1 : 0, pidPct, isnan(pidUscita) ? -1.0f : pidUscita, isnan(pidErr) ? 0.0f : pidErr, pidI, pidTenuta);
  return String(b);
}

// ---------------------------------------------------------------- LOGICA
void tgAvvisa(const String &testo);
bool inSicura = false;   // per avvisare su Telegram quando si entra/esce
void richiediRiavvio();
String riavvioCausa;              // causa di un riavvio deciso dal firmware (letta all'avvio)
int dgTentativo = 0;              // tentativi falliti di fila nella lettura in corso
unsigned long dgRiprovaAlle = 0;  // se != 0: millis() del prossimo tentativo
unsigned long dgPausaSecondarie = 0;  // millis() dell'ultima lettura persa (0 = nessuna)

void ciclo() {
  if (token.isEmpty()) return;
  if ((nSens == 0 || sensorId.isEmpty()) && !trovaSensore()) return;
  bool ok = leggiTemperatura();
  // una lettura fallita non cambia nulla: riprova dopo 4 s, fino a 3 tentativi; intanto vale l'ultimo valore
  if (ok) dgTentativo = 0;
  else {
    tgReset();   // libera la memoria della connessione Telegram (si ricollega da sola) per il prossimo tentativo
    if (++dgTentativo < 3) dgRiprovaAlle = millis() + 4000UL;
    else {
      dgTentativo = 0; dgAzzeraSeNuovoGiorno(); dgPerseOggi++;
      dgPausaSecondarie = millis();   // per 5 minuti niente controllo versione: memoria al termometro
      // ultima difesa: se da 10 minuti nessuna lettura riesce per mancanza di memoria (l'hub risponde ma l'ESP32
      // non riesce ad aprire la connessione), riavvio controllato: i dati sono salvati e torna tutto in ~15 s.
      // Al massimo un riavvio ogni 30 minuti (conta il tempo dall'avvio).
      if (millis() - dgUltimoOk > 10 * 60000UL && millis() > 30 * 60000UL && dgUltimoErr.indexOf("Memory allocation") >= 0) {
        Serial.println("[DG] memoria bloccata: riavvio controllato");
        prefs.putString("rRiav", "memoria bloccata per il DIRIGERA");
        richiediRiavvio();
      }
    }
  }
  aggiornaAnticipo();

  pidUsato = false;   // diventa true solo se in questo giro regola il PID
  if (!attivo) { millApplicaPotenza(); return; }
  // termometro della stanza assente da 5 minuti: si usa la temperatura della Mill (riserva);
  // se manca anche quella, modalita' sicura (la Mill si regola da sola sull'obiettivo)
  bool tAssente5 = ultimaLettura == 0 ? millis() > 300000UL : millis() - ultimaLettura > 300000UL;
  bool millTempOk = !isnan(millTemp) && millTempMs && millis() - millTempMs < 180000UL;
  bool riserva = tAssente5 && millTempOk;
  bool sensoreScaduto = !riserva && (ultimaLettura == 0 || millis() - ultimaLettura > TIMEOUT_SENSORE_MIN * 60000UL);
  if (riserva != tempRiserva) {
    tempRiserva = riserva;
    tgAvvisa(riserva ? "Termometro della stanza non raggiungibile: uso la temperatura misurata dalla stufa Mill (" + String(millTemp, 1) +
                           " °C) finché non torna."
                     : String("Termometro della stanza di nuovo raggiungibile: torno a usarlo."));
    mqStatoCambiato = true;
  }
  if (sensoreScaduto != inSicura) {
    inSicura = sensoreScaduto;
    tgAvvisa(inSicura ? "Attenzione: termometro non raggiungibile. La stufa passa in modalità sicura e si regola da sola a " +
                            String(obiettivo(), 1) + " °C."
                      : "Controllo normale ripristinato.");
  }
  if (sensoreScaduto) { millApplicaPotenza(); applica(SICURA); return; }   // la stufa si regola da sola (ha la precedenza)
  if (finestraAttiva) { applica(FINESTRA); return; } // finestra aperta: pausa (il PID resta fermo)
  if (!ok && !riserva) return;

  float ob = obiettivo();
  float t = riserva ? millTemp : tempStanza;
  if (pidOn) { pidPasso(t, ob); return; }
  millApplicaPotenza();   // senza PID: potenza normale (o ridotta dal limite)
  if (t < ob - ISTERESI_BASSA) applica(RISCALDA);
  else if (t > ob + ISTERESI_ALTA) applica(RIPOSO);
  else if (stato == SCONOSCIUTO || stato == SICURA || stato == FINESTRA) applica(RIPOSO);
  else applica(stato);   // dentro la fascia: mantiene lo stato
}

// ---------------------------------------------------------------- PAGINA WEB
const char *nomeStato() {
  switch (stato) {
    case RISCALDA: return "sta scaldando";
    case RIPOSO:   return "in pausa";
    case SICURA:   return "modalit&agrave; sicura (termometro non raggiungibile)";
    case MANUALE:  return "controllo automatico spento (programma app Mill)";
    case FINESTRA: return "in pausa (finestra aperta)";
    default:       return "in avvio";
  }
}

void impostaAttivo(bool on) {
  attivo = on; prefs.putBool("attivo", attivo);
  // controllo spento: la stufa torna al suo programma settimanale dell'app Mill
  if (!attivo) { millPost("/operation-mode", "{\"mode\":\"Weekly program\"}"); stato = MANUALE; }
  else { stato = SCONOSCIUTO; ultimoPoll = 0; }
}

// ---------------------------------------------------------------- TELEGRAM
String tgOwner;              // chat id del proprietario (64 bit, salvato come testo)
long tgOffset = 0;
bool tgPronto = false;       // false finche' non sono stati scartati i messaggi vecchi
unsigned long ultimoTg = 0;

// Un solo client TLS per Telegram, tenuto aperto tra una chiamata e l'altra (keep-alive):
// niente handshake TLS a ogni poll. Si chiude e si riapre solo dopo un errore.
WiFiClientSecure tgClient;
HTTPClient tgHttp;
int tgFallimenti = 0;               // fallimenti consecutivi
unsigned long tgPrimoFallimento = 0;
const int TG_SOGLIA_ERRORE = 5;     // errore in pagina solo dopo 5 fallimenti di fila

String tgUrl(const String &metodo) { return String("https://api.telegram.org/bot") + tgToken + "/" + metodo; }

void tgReset() { tgHttp.end(); tgClient.stop(); }

// Intervallo di polling: 3 s normalmente, piu' lungo se Telegram non risponde.
unsigned long tgIntervallo() {
  if (tgFallimenti >= 6) return 30000UL;
  if (tgFallimenti >= 3) return 10000UL;
  return TG_SECONDI * 1000UL;
}

void tgSuccesso() {
  if (tgFallimenti) Serial.printf("[TG] di nuovo raggiungibile dopo %d tentativi falliti\n", tgFallimenti);
  tgFallimenti = 0;
  erroreRisolto("Telegram");
}

void tgFallito(const char *metodo, int rc) {
  if (tgFallimenti == 0) tgPrimoFallimento = millis();
  tgFallimenti++;
  tgReset();
  // non stampa l'URL: contiene il token del bot
  Serial.printf("[TG] %s fallito: %d %s (di fila: %d, heap %u, blocco max %u)\n", metodo, rc,
                rc < 0 ? HTTPClient::errorToString(rc).c_str() : "", tgFallimenti, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  if (tgFallimenti >= TG_SOGLIA_ERRORE) {
    unsigned long minuti = (millis() - tgPrimoFallimento) / 60000UL;
    segnalaErrore("Telegram", "Telegram non raggiungibile da " +
                                  (minuti < 1 ? String("meno di un minuto") : String(minuti) + (minuti == 1 ? " minuto" : " minuti")) +
                                  " (" + metodo + " HTTP " + rc + ")", true);
  }
}

// Esegue la richiesta sul client condiviso. Ritorna il codice HTTP e, se 200, il corpo in risposta.
int tgRichiesta(const String &metodo, const String &query, const String *body, String &risposta) {
  tgHttp.setReuse(true);
  tgHttp.setConnectTimeout(5000);
  tgHttp.setTimeout(8000);
  if (!tgHttp.begin(tgClient, tgUrl(metodo + query))) return HTTPC_ERROR_CONNECTION_REFUSED;
  int rc;
  if (body) { tgHttp.addHeader("Content-Type", "application/json"); rc = tgHttp.POST(*body); }
  else rc = tgHttp.GET();
  if (rc == 200) risposta = tgHttp.getString();      // legge tutto, cosi' la connessione resta riusabile
  else if (rc > 0) tgHttp.getString();
  tgHttp.end();
  return rc;
}

bool tgInvia(const String &chat, const String &testo, bool tastiera = true) {
  JsonDocument d;
  d["chat_id"] = chat;
  d["text"] = testo;
  if (tastiera) {
    JsonObject rm = d["reply_markup"].to<JsonObject>();
    JsonArray kb = rm["keyboard"].to<JsonArray>();
    JsonArray r1 = kb.add<JsonArray>(); r1.add("Stato");
    JsonArray r2 = kb.add<JsonArray>(); r2.add("Comfort"); r2.add("Sonno"); r2.add("Assente");
    JsonArray r3 = kb.add<JsonArray>(); r3.add("Programma"); r3.add("Consumi");
    rm["resize_keyboard"] = true;
    rm["is_persistent"] = true;
  }
  String body, risposta; serializeJson(d, body);
  int rc = tgRichiesta("sendMessage", "", &body, risposta);
  // connessione non riuscita o caduta prima dell'invio: il messaggio non e' partito, riprova una volta
  if (rc == HTTPC_ERROR_CONNECTION_REFUSED || rc == HTTPC_ERROR_SEND_HEADER_FAILED ||
      rc == HTTPC_ERROR_SEND_PAYLOAD_FAILED || rc == HTTPC_ERROR_CONNECTION_LOST) {
    tgReset();
    rc = tgRichiesta("sendMessage", "", &body, risposta);
  }
  if (rc != 200) { tgFallito("sendMessage", rc); return false; }
  tgSuccesso();
  return true;
}

void tgAvvisa(const String &testo) { if (tgOwner.length()) tgInvia(tgOwner, testo); }

// Ora (HH:MM) tra 'secondi' secondi
String oraTra(long secondi) {
  time_t t = time(nullptr) + secondi;
  struct tm tt;
  localtime_r(&t, &tt);
  return hhmm(tt.tm_hour * 60 + tt.tm_min);
}

String testoConsumi() {
  return "Consumo oggi: " + String(whOggi / 1000.0, 2) + " kWh (" + String(whOggi / 1000.0 * prezzo, 2) + " €)" +
         "\nIeri: " + String(whIeri / 1000.0, 2) + " kWh (" + String(whIeri / 1000.0 * prezzo, 2) + " €)" +
         "\nPotenza ora: " + String(potenzaUtile, 0) + " W" +
         "\nPrezzo: " + String(prezzo, 3) + " €/kWh (stima dalla potenza della stufa)";
}

String testoStato() {
  char modo = modoAttuale();
  String s = "Stanza: " + (isnan(tempStanza) ? String("--") : String(tempStanza, 1)) + " °C";
  if (!isnan(umidita)) s += ", umidità " + String(umidita, 0) + "%";
  s += "\nTermometro: " + sensorName;
  if (stufaSpenta) s += "\nSTUFA SPENTA (solo antigelo " + String(antigelo, 1) + " °C). Per riaccenderla scrivi: accendi";
  s += "\nModalità: " + String(nomeModo(modo)) + " " + String(tempModo(modo), 1) + " °C";
  if (sostituisci) s += " (sostituita fino al prossimo cambio)";
  if (stufaSpenta) s += " (non usata: stufa spenta)";
  if (anticipoInCorso)
    s += "\nAvvio anticipato: già a " + String(tempModo(anticipoModo), 1) + " °C per " + nomeModo(anticipoModo) + " delle " + hhmm(anticipoOra);
  if (finestraAttiva) {
    long resto = ((long)FINESTRA_MS - (long)(millis() - finestraInizio)) / 1000;
    s += "\nFinestra aperta: pausa fino alle " + oraTra(resto > 0 ? resto : 0);
  }
  String stufa = nomeStato(); stufa.replace("&agrave;", "à");
  s += "\nStufa: " + stufa;
  s += "\n" + testoCasa();
  String pc = prossimoCambio();
  if (pc.length()) s += "\nProssimo cambio: " + pc;
  s += "\nTemperature: Comfort " + String(tComfort, 1) + ", Sonno " + String(tSonno, 1) + ", Assente " + String(tAssente, 1);
  s += "\nConsumo oggi: " + String(whOggi / 1000.0, 2) + " kWh (" + String(whOggi / 1000.0 * prezzo, 2) + " €), ieri " +
       String(whIeri / 1000.0, 2) + " kWh";
  s += "\nVelocità di riscaldamento: " + String(velocita, 1) + " °C/h";
  return s;
}

const char *TG_AIUTO =
  "Comandi:\n"
  "Stato - temperatura e modalità\n"
  "Comfort / Sonno / Assente - sostituisci fino al prossimo cambio di fascia\n"
  "Programma - torna a seguire il programma\n"
  "Spegni / Accendi - spegne la stufa finché non la riaccendi (resta l'antigelo) / la riaccende sul programma\n"
  "Limite - potenza della casa e stato del limite; Limite on/off - attiva o spegne la pausa per potenza\n"
  "Soglia 3200 / Rientro 2800 - watt della casa oltre cui la stufa si riduce (poi pausa) / sotto cui riparte\n"
  "Pid on/off - potenza dosata sul termometro (on) o vecchio acceso/spento (off); Pid - stato\n"
  "Potenza 90 - potenza massima normale della stufa (%)\n"
  "Comfort 21 / Sonno 17.5 / Assente 16 - cambia la temperatura della modalità\n"
  "Auto off / Auto on - spegne o riaccende il controllo automatico\n"
  "Antigelo 7 - temperatura minima con la stufa spenta\n"
  "Consumi - notte, oggi, ieri, mese e stima di fine mese\n"
  "Riepilogo on/off - messaggio dei consumi ogni mattina alle 10\n"
  "Posizione Nome del comune - per la temperatura esterna (Open-Meteo)\n"
  "Meteo - temperatura esterna di oggi e ieri\n"
  "Anticipo on/off - avvio anticipato prima delle fasce più calde\n"
  "Finestra on/off - pausa se la stanza si raffredda di colpo\n"
  "Prezzo 0.33 - prezzo dell'energia in €/kWh\n"
  "Allarme 15 - avviso se la stanza scende sotto questa temperatura\n"
  "Resoconto - resoconto della settimana in corso\n"
  "Diagnostica - stato tecnico dell'ESP32\n"
  "Riavvia - riavvia l'ESP32\n"
  "Versione - versione installata e disponibile\n"
  "Aggiorna - installa la nuova versione del firmware";

// definite piu' avanti
String testoRiepilogo();
String cmdRiepilogo(String v);
String cmdConsumiGiorno(const String &v);
extern bool cPubblicaGiorni, cPubblicaOre, cPubblicaAltri;
String cmdPosizione(const String &v);
String testoMeteo();
void posizioneLoop();
extern int cUltimaOra;
void consumiSalvaGiorni();
void consumiSalvaOre();
String testoDiagnostica();
String testoResoconto();
String cmdAggiorna();
String cmdVersione();
String cmdRiavvia();
String testoCasa();
extern String limDaOra;
int stufaWOra();
String cmdPid(String v);
String pidJson();
extern bool pidOn, pidUsato;
extern int pidPct;
extern float pidUscita, pidErr;
String cmdPotenzaMax(const String &v);
String cmdLimiteOn(String v);
String cmdSoglia(const String &v, bool rientro);
String limiteJson();
bool casaValida();
extern int casaW;
extern String tyStato;

// ---- impostazioni (comuni a Telegram, MQTT e pagina web). esitoOk = false se il valore non e' valido.
String esito(bool ok, const String &testo) { esitoOk = ok; return testo; }

bool leggiNumero(String v, float &x) {
  v.trim(); v.replace(",", ".");
  if (v.isEmpty() || !(isDigit(v[0]) || v[0] == '-' || v[0] == '.')) return false;
  x = v.toFloat();
  return true;
}

String cmdAntigelo(const String &v) {
  float x;
  if (!leggiNumero(v, x) || x < 5 || x > 15) return esito(false, "Antigelo non valido: usa un valore tra 5 e 15.");
  antigelo = x; prefs.putFloat("antig", x); ultimoPoll = 0;
  return esito(true, "Antigelo impostato a " + String(x, 1) + " °C.");
}

String cmdPrezzo(const String &v) {
  float x;
  if (!leggiNumero(v, x) || x < 0 || x > 2) return esito(false, "Prezzo non valido: usa un valore tra 0 e 2 €/kWh.");
  prezzo = x; prefs.putFloat("prezzo", x);
  return esito(true, "Prezzo impostato a " + String(x, 3) + " €/kWh.");
}

String cmdAllarme(const String &v) {
  float x;
  if (!leggiNumero(v, x) || x < 0 || x > 25) return esito(false, "Soglia non valida: usa un valore tra 0 e 25.");
  allarmeMin = x; prefs.putFloat("allMin", x);
  return esito(true, "Avviso se la stanza resta sotto " + String(x, 1) + " °C per 10 minuti.");
}

String cmdAnticipo(String v) {
  v.trim(); v.toLowerCase();
  if (v != "on" && v != "off") return esito(false, "Valore non valido: usa on o off.");
  anticipoOn = v == "on"; prefs.putBool("antic", anticipoOn); aggiornaAnticipo(); ultimoPoll = 0;
  return esito(true, anticipoOn ? "Avvio anticipato attivo." : "Avvio anticipato disattivato.");
}

String cmdFinestra(String v) {
  v.trim(); v.toLowerCase();
  if (v != "on" && v != "off") return esito(false, "Valore non valido: usa on o off.");
  finestraOn = v == "on"; prefs.putBool("finOn", finestraOn);
  return esito(true, finestraOn ? "Rilevamento finestra aperta attivo." : "Rilevamento finestra aperta disattivato.");
}

bool mqStatoCambiato = false;   // ripubblica subito lo stato

// Spegne (true) o riaccende (false) la stufa. Riaccesa torna al programma.
String cmdSpenta(bool spegni) {
  bool cambia = spegni != stufaSpenta;
  stufaSpenta = spegni;
  if (cambia) prefs.putBool("spenta", spegni);
  if (spegni) impostaSost(0);
  ultimoPoll = 0; aggiornaAnticipo(); mqStatoCambiato = true;   // applica e ripubblica subito
  if (spegni)
    return esito(true, String(cambia ? "Stufa spenta" : "Stufa già spenta") + ": resta spenta finché non la riaccendi (scrivi accendi). "
                       "Protezione antigelo attiva: scalda solo se la stanza scende sotto " + String(antigelo, 1) + " °C.");
  char m = modoAttuale();
  return esito(true, String(cambia ? "Stufa riaccesa" : "Stufa già accesa") + ": segue il programma, ora " + nomeModo(m) + " " +
                     String(tempModo(m), 1) + " °C.");
}

// Porta un comando nella forma "comfort 21": minuscolo, senza "/" iniziale ne' "@nomebot".
String normalizzaComando(String testo) {
  testo.trim(); testo.toLowerCase();
  if (testo.startsWith("/")) testo.remove(0, 1);
  int at = testo.indexOf('@');                    // "/stato@nomebot"
  if (at >= 0) { int sp = testo.indexOf(' ', at); testo.remove(at, sp < 0 ? testo.length() - at : sp - at); }
  return testo;
}

// Esegue un comando testuale (bot Telegram e MQTT) e ritorna la risposta da mostrare.
String eseguiComando(String testo) {
  testo = normalizzaComando(testo);
  String parola = testo, valore;
  int sp = testo.indexOf(' ');
  if (sp >= 0) { parola = testo.substring(0, sp); valore = testo.substring(sp + 1); valore.trim(); valore.replace(",", "."); }

  char lettera = parola == "comfort" ? 'C' : parola == "sonno" ? 'S' : parola == "assente" ? 'A' : 0;
  if (parola == "start" || parola == "stato") {
    return testoStato();
  } else if (parola == "pid") {
    return cmdPid(valore);
  } else if (parola == "potenza" && valore.length()) {
    return cmdPotenzaMax(valore);
  } else if (parola == "limite") {
    return valore.isEmpty() ? testoCasa() : cmdLimiteOn(valore);
  } else if (parola == "soglia" && valore.length()) {
    return cmdSoglia(valore, false);
  } else if (parola == "rientro" && valore.length()) {
    return cmdSoglia(valore, true);
  } else if (parola == "spegni" || parola == "spento" || parola == "spenta") {
    return cmdSpenta(true);
  } else if (parola == "accendi" || parola == "acceso" || parola == "accesa") {
    return cmdSpenta(false);
  } else if (lettera && valore.isEmpty()) {
    if (stufaSpenta) { stufaSpenta = false; prefs.putBool("spenta", false); mqStatoCambiato = true; }   // un modo la riaccende
    impostaSost(lettera); ultimoPoll = 0;
    String pc = prossimoCambio();
    return String(nomeModo(lettera)) + " " + String(tempModo(lettera), 1) + " °C fino al prossimo cambio di fascia" +
           (pc.length() ? " (" + pc + ")." : ".");
  } else if (lettera) {
    float v = valore.toFloat();
    if (v < 5 || v > 28) return "Temperatura non valida: usa un valore tra 5 e 28.";
    if (lettera == 'C') { tComfort = v; prefs.putFloat("tC", v); }
    if (lettera == 'S') { tSonno = v; prefs.putFloat("tS", v); }
    if (lettera == 'A') { tAssente = v; prefs.putFloat("tA", v); }
    ultimoPoll = 0;
    return String(nomeModo(lettera)) + " impostato a " + String(v, 1) + " °C.";
  } else if (parola == "programma") {
    if (stufaSpenta) return cmdSpenta(false);
    impostaSost(0); ultimoPoll = 0;
    char m = modoAttuale();
    return "Segue il programma: ora " + String(nomeModo(m)) + " " + String(tempModo(m), 1) + " °C.";
  } else if (parola == "auto" && (valore == "off" || valore == "on")) {
    impostaAttivo(valore == "on");
    return attivo ? "Controllo automatico riacceso." : "Controllo automatico spento: la stufa segue il programma dell'app Mill.";
  } else if (parola == "antigelo") {
    return valore.isEmpty() ? "Antigelo: " + String(antigelo, 1) + " °C." : cmdAntigelo(valore);
  } else if (parola == "prezzo") {
    return valore.isEmpty() ? "Prezzo: " + String(prezzo, 3) + " €/kWh." : cmdPrezzo(valore);
  } else if (parola == "allarme") {
    return valore.isEmpty() ? "Avviso sotto " + String(allarmeMin, 1) + " °C." : cmdAllarme(valore);
  } else if (parola == "anticipo" && valore.length()) {
    return cmdAnticipo(valore);
  } else if (parola == "finestra" && valore.length()) {
    return cmdFinestra(valore);
  } else if (parola == "consumi" || parola == "consumo") {
    return testoRiepilogo();
  } else if (parola == "riepilogo") {
    return cmdRiepilogo(valore);
  } else if (parola == "posizione") {
    return cmdPosizione(valore);
  } else if (parola == "meteo") {
    return testoMeteo();
  } else if (parola == "provaora") {   // prova: al prossimo minuto esegue il cambio d'ora (salva e pubblica)
    struct tm t; if (!oraLocale(t)) return "Ora non sincronizzata.";
    cUltimaOra = (t.tm_hour + 23) % 24; return "Cambio d'ora simulato entro un minuto.";
  } else if (parola == "diagnostica") {
    return testoDiagnostica();
  } else if (parola == "resoconto") {
    return testoResoconto();
  } else if (parola == "riavvia") {
    return cmdRiavvia();
  } else if (parola == "versione") {
    return cmdVersione();
  } else if (parola == "aggiorna") {
    return cmdAggiorna();
  }
  return TG_AIUTO;
}

void tgComando(const String &chat, const String &nome, const String &testo) {
  if (tgOwner.isEmpty()) {
    if (normalizzaComando(testo) != "start") { tgInvia(chat, "Scrivi /start per collegarti al bot.", false); return; }
    tgOwner = chat; prefs.putString("tgOwner", chat);
    tgInvia(chat, "Ciao " + nome + ", il bot ora risponde solo a te.\n\n" + testoStato() + "\n\n" + TG_AIUTO);
    return;
  }
  if (chat != tgOwner) { tgInvia(chat, "Non autorizzato", false); return; }
  tgInvia(chat, eseguiComando(testo));
}

void tgPoll() {
  String risposta;
  bool giaAperta = tgClient.connected();
  unsigned long t0 = millis();
  int rc = tgRichiesta("getUpdates", "?timeout=0&limit=5&offset=" + String(tgOffset), nullptr, risposta);
  // riepilogo sulla seriale una volta al minuto
  static unsigned long statInizio = 0, statMs = 0, statMsMax = 0; static int statOk = 0, statKo = 0, statRiuso = 0;
  unsigned long durata = millis() - t0;
  if (rc == 200) { statOk++; statMs += durata; if (durata > statMsMax) statMsMax = durata; } else statKo++;
  if (giaAperta) statRiuso++;
  if (millis() - statInizio > 60000UL) {
    Serial.printf("[TG] ultimo minuto: %d ok (media %lu ms, max %lu ms), %d falliti, %d su connessione gia' aperta, heap %u, blocco max %u\n",
                  statOk, statOk ? statMs / statOk : 0, statMsMax, statKo, statRiuso, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    statInizio = millis(); statMs = statMsMax = 0; statOk = statKo = statRiuso = 0;
  }
  if (rc != 200) { tgFallito("getUpdates", rc); return; }
  tgSuccesso();
  JsonDocument filtro;
  filtro["result"][0]["update_id"] = true;
  filtro["result"][0]["message"]["chat"]["id"] = true;
  filtro["result"][0]["message"]["from"]["first_name"] = true;
  filtro["result"][0]["message"]["text"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, risposta, DeserializationOption::Filter(filtro));
  risposta = String();
  if (e) { segnalaErrore("Telegram", String("JSON Telegram: ") + e.c_str()); return; }
  for (JsonObject u : doc["result"].as<JsonArray>()) {
    tgOffset = u["update_id"].as<long>() + 1;
    if (!tgPronto) continue;                       // all'avvio scarta i messaggi vecchi
    if (u["message"]["text"].isNull()) continue;
    char chat[24];
    snprintf(chat, sizeof(chat), "%lld", u["message"]["chat"]["id"].as<long long>());
    tgComando(chat, u["message"]["from"]["first_name"] | "", u["message"]["text"].as<String>());
  }
  if (doc["result"].size() < 5) tgPronto = true;
}

// ---------------------------------------------------------------- STORICO 24 ORE (in RAM)
// Un campione ogni 10 minuti: temperatura media, obiettivo medio, frazione del tempo in RISCALDA.
const int ST_N = 144;
const long ST_PASSO = 600;
const int16_t ST_NULLO = INT16_MIN;
int16_t stTemp[ST_N], stObj[ST_N];   // decimi di grado
uint8_t stSc[ST_N];                  // percento, 255 = mancante
uint8_t stPw[ST_N];                  // potenza media della Mill / 10 W, 255 = mancante (Mill non raggiungibile)
int stInizio = 0, stConta = 0;
time_t stUltimo = 0;                 // epoch del campione piu' recente
// periodo in corso
time_t accSlot = 0;
float accT = 0, accO = 0;
int accNT = 0, accNO = 0, accMin = 0, accRisc = 0;
float accP = 0; int accNP = 0;
bool mqStoriaDaPubblicare = false;

int stIdx(int k) { return (stInizio + k) % ST_N; }   // k = 0 il piu' vecchio

void stAggiungi(int16_t t, int16_t o, uint8_t sc, uint8_t pw = 255) {
  int i = (stInizio + stConta) % ST_N;
  if (stConta < ST_N) stConta++; else stInizio = (stInizio + 1) % ST_N;
  stTemp[i] = t; stObj[i] = o; stSc[i] = sc; stPw[i] = pw;
}

// Chiude il periodo accumulato e lo aggiunge allo storico (riempie di null eventuali buchi).
void stChiudi() {
  if (!accSlot || !accMin) return;
  if (stConta && accSlot <= stUltimo) return;
  if (stConta) {
    long vuoti = (accSlot - stUltimo) / ST_PASSO - 1;
    if (vuoti >= ST_N) stConta = 0;
    else for (long i = 0; i < vuoti; i++) stAggiungi(ST_NULLO, ST_NULLO, 255);
  }
  stAggiungi(accNT ? (int16_t)lroundf(accT / accNT * 10) : ST_NULLO, accNO ? (int16_t)lroundf(accO / accNO * 10) : ST_NULLO,
             (uint8_t)lroundf(accRisc * 100.0f / accMin), accNP ? (uint8_t)min(lroundf(accP / accNP / 10), 254L) : 255);
  stUltimo = accSlot;
  mqStoriaDaPubblicare = true;
}

// {"t0":...,"passo":600,"temp":[...],"obj":[...],"sc":[...]} scritto a pezzi, senza String grandi
void storiaScrivi(Print &o) {
  o.print("{\"t0\":");
  if (stConta) o.print((long)(stUltimo - (time_t)(stConta - 1) * ST_PASSO)); else o.print("null");
  o.print(",\"passo\":600,\"temp\":[");
  for (int k = 0; k < stConta; k++) {
    if (k) o.print(',');
    int16_t v = stTemp[stIdx(k)];
    if (v == ST_NULLO) o.print("null"); else o.print(v / 10.0, 1);
  }
  o.print("],\"obj\":[");
  for (int k = 0; k < stConta; k++) {
    if (k) o.print(',');
    int16_t v = stObj[stIdx(k)];
    if (v == ST_NULLO) o.print("null"); else o.print(v / 10.0, 1);
  }
  o.print("],\"sc\":[");
  for (int k = 0; k < stConta; k++) {
    if (k) o.print(',');
    uint8_t v = stSc[stIdx(k)];
    if (v == 255) o.print("null"); else o.print(v / 100.0, 2);
  }
  o.print("],\"pw\":[");   // potenza media in W
  for (int k = 0; k < stConta; k++) {
    if (k) o.print(',');
    uint8_t v = stPw[stIdx(k)];
    if (v == 255) o.print("null"); else o.print((int)v * 10);
  }
  o.print("]}");
}

class ContaPrint : public Print {
 public:
  size_t n = 0;
  size_t write(uint8_t) override { n++; return 1; }
  size_t write(const uint8_t *, size_t l) override { n += l; return l; }
};

// Raccoglie i byte in blocchi da 256 e li passa a 'invia'
class BloccoPrint : public Print {
 public:
  explicit BloccoPrint(std::function<void(const uint8_t *, size_t)> f) : invia(f) {}
  size_t write(uint8_t c) override { b[n++] = c; if (n == sizeof(b)) svuota(); return 1; }
  size_t write(const uint8_t *p, size_t l) override { for (size_t i = 0; i < l; i++) write(p[i]); return l; }
  void svuota() { if (n) { invia(b, n); n = 0; } }
 private:
  std::function<void(const uint8_t *, size_t)> invia;
  uint8_t b[256];
  size_t n = 0;
};

// ---------------------------------------------------------------- MQTT (broker cloud con TLS)
// Certificati radice per il broker MQTT (si sceglie in config.h con MQTT_CA).
// ISRG Root X1 (Let's Encrypt, es. HiveMQ Cloud), scade il 04/06/2035.
#define PEM_ISRG_X1 \
"-----BEGIN CERTIFICATE-----\n" \
"MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw\n" \
"TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh\n" \
"cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4\n" \
"WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu\n" \
"ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY\n" \
"MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc\n" \
"h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+\n" \
"0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U\n" \
"A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW\n" \
"T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH\n" \
"B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC\n" \
"B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv\n" \
"KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn\n" \
"OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn\n" \
"jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw\n" \
"qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI\n" \
"rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV\n" \
"HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq\n" \
"hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL\n" \
"ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ\n" \
"3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK\n" \
"NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5\n" \
"ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur\n" \
"TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC\n" \
"jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc\n" \
"oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq\n" \
"4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA\n" \
"mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d\n" \
"emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=\n" \
"-----END CERTIFICATE-----\n"

// DigiCert Global Root G2 (es. EMQX Cloud Serverless, *.emqxsl.com), scade il 15/01/2038.
#define PEM_DIGICERT_G2 \
"-----BEGIN CERTIFICATE-----\n" \
"MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh\n" \
"MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n" \
"d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH\n" \
"MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT\n" \
"MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n" \
"b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG\n" \
"9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI\n" \
"2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx\n" \
"1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ\n" \
"q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz\n" \
"tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ\n" \
"vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP\n" \
"BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV\n" \
"5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY\n" \
"1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4\n" \
"NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG\n" \
"Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91\n" \
"8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe\n" \
"pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n" \
"MrY=\n" \
"-----END CERTIFICATE-----\n"

const char *MQTT_CA_ISRG_X1 = PEM_ISRG_X1;
const char *MQTT_CA_DIGICERT_G2 = PEM_DIGICERT_G2;
const char *MQTT_CA_TUTTI = PEM_ISRG_X1 PEM_DIGICERT_G2;   // accetta entrambi
#ifndef MQTT_CA
#define MQTT_CA MQTT_CA_TUTTI
#endif

WiFiClientSecure mqClient;          // client TLS dedicato all'MQTT
PubSubClient mqtt(mqClient);
bool mqAbilitato() { return strlen(MQTT_HOST) > 0; }
String mqClientId;
unsigned long mqUltimoTentativo = 0;
unsigned long mqUltimaPubblicazione = 0, mqUltimoControllo = 0;
bool mqForzaPubblica = true;
String mqFirma;                     // contenuto dell'ultima pubblicazione, per pubblicare subito ai cambi
int mqFallimenti = 0;
unsigned long mqPrimoFallimento = 0;
String mqMotivo = "in attesa del primo collegamento";
const int MQ_SOGLIA_ERRORE = 5;     // errore in pagina solo dopo 5 fallimenti di fila
bool mqPrimaConnessione = true;
unsigned long mqRiconnessioni = 0;  // collegamenti riusciti dopo il primo
unsigned long mqDiagUltima = 0;     // ultima pubblicazione di diag e settimana
bool mqAggPubblica = true;          // ripubblicare "aggiornamento"
unsigned long mqDisconnessoDa = 0;  // millis() da quando l'MQTT e' scollegato con il Wi-Fi presente
bool mqAvvisato = false;

String mqTopic(const char *nome) { return String(MQTT_BASE) + "/" + nome; }

// Attesa tra un tentativo e l'altro: 15 s, poi 30 s, 60 s, al massimo 2 minuti.
unsigned long mqAttesa() {
  if (mqFallimenti >= 6) return 120000UL;
  if (mqFallimenti >= 4) return 60000UL;
  if (mqFallimenti >= 2) return 30000UL;
  return 15000UL;
}

const char *mqStatoTesto(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "timeout della connessione";
    case MQTT_CONNECTION_LOST:         return "connessione persa";
    case MQTT_CONNECT_FAILED:          return "collegamento al server non riuscito";
    case MQTT_DISCONNECTED:            return "scollegato";
    case MQTT_CONNECT_BAD_PROTOCOL:    return "protocollo non supportato";
    case MQTT_CONNECT_BAD_CLIENT_ID:   return "client id rifiutato";
    case MQTT_CONNECT_UNAVAILABLE:     return "server non disponibile";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "utente o password errati";
    case MQTT_CONNECT_UNAUTHORIZED:    return "non autorizzato";
    default:                           return "errore sconosciuto";
  }
}

const char *stufaBreve() {
  switch (stato) {
    case RISCALDA: return "scalda";
    case RIPOSO:   return "pausa";
    case SICURA:   return "sicura";
    case MANUALE:  return "manuale";
    case FINESTRA: return "finestra";
    default:       return "avvio";
  }
}

String programmaJson() {
  JsonDocument d;
  JsonArray a = d.to<JsonArray>();
  for (int g = 0; g < 7; g++) a.add(prog[g]);
  String s; serializeJson(d, s);
  return s;
}

// Pubblica "storia" (retained, ~3 KB) a flusso: prima conta i byte, poi li scrive a blocchi di 256.
void mqPubblicaStoria() {
  mqStoriaDaPubblicare = false;
  ContaPrint c;
  storiaScrivi(c);
  String t = mqTopic("storia");
  if (!mqtt.beginPublish(t.c_str(), c.n, true)) { Serial.println("[MQTT] storia: beginPublish fallito"); return; }
  size_t scritti = 0;
  BloccoPrint b([&scritti](const uint8_t *p, size_t l) { scritti += mqtt.write(p, l); });
  storiaScrivi(b);
  b.svuota();
  mqtt.endPublish();
  if (scritti != c.n) Serial.printf("[MQTT] storia: scritti %u di %u byte\n", (unsigned)scritti, (unsigned)c.n);
}

// Pubblica tutti i topic (retained). Lo fa ogni 60 s, oppure subito se qualcosa e' cambiato.
void mqPubblicaSeServe() {
  if (!mqtt.connected()) return;
  if (!mqForzaPubblica && millis() - mqUltimoControllo < 2000UL) return;
  mqUltimoControllo = millis();

  if (mqStoriaDaPubblicare) mqPubblicaStoria();

  char modo = modoAttuale();
  String sTemp = isnan(tempStanza) ? String() : String(tempStanza, 1);
  String sUmid = isnan(umidita) ? String() : String(umidita, 1);
  String sObiettivo = String(obiettivo(), 1);
  String sComfort = String(tComfort, 1), sSonno = String(tSonno, 1), sAssente = String(tAssente, 1);
  String sProssimo = prossimoCambio();
  String sProg = programmaJson();
  String sAntigelo = String(antigelo, 1), sVelocita = String(velocita, 2), sAllarme = String(allarmeMin, 1);
  char sCons[200];
  snprintf(sCons, sizeof(sCons), "{\"oggi_kwh\":%.3f,\"ieri_kwh\":%.3f,\"oggi_eur\":%.2f,\"ieri_eur\":%.2f,\"potenza_w\":%ld,\"prezzo\":%.3f}",
           whOggi / 1000.0, whIeri / 1000.0, whOggi / 1000.0 * prezzo, whIeri / 1000.0 * prezzo, lroundf(potenzaUtile), prezzo);

  JsonDocument d;
  if (sTemp.length()) d["temperatura"] = serialized(sTemp);
  if (sUmid.length()) d["umidita"] = serialized(sUmid);
  const char *sModo = stufaSpenta ? "Spenta" : nomeModo(modo);
  const char *sStufa = stufaSpenta ? "spenta" : (pausaLimiteAttiva() && attivo) ? "limite" : stufaBreve();
  String sLimite = limiteJson();
  d["modo"] = sModo;
  d["spenta"] = stufaSpenta ? 1 : 0;
  d["obiettivo"] = serialized(sObiettivo);
  d["stufa"] = sStufa;
  d["sostituita"] = sostituisci ? 1 : 0;
  d["comfort"] = serialized(sComfort);
  d["sonno"] = serialized(sSonno);
  d["assente"] = serialized(sAssente);
  d["auto"] = attivo ? "on" : "off";
  d["prossimo"] = sProssimo;
  d["termometro"] = sensorName;
  d["antigelo"] = serialized(sAntigelo);
  d["anticipo"] = anticipoOn ? "on" : "off";
  d["anticipo_in_corso"] = anticipoInCorso ? 1 : 0;
  d["velocita"] = serialized(sVelocita);
  d["finestra_on"] = finestraOn ? "on" : "off";
  d["finestra"] = finestraAttiva ? 1 : 0;
  d["allarme_min"] = serialized(sAllarme);
  d["limite_pausa"] = pausaLimiteAttiva() ? 1 : 0;
  d["stufa_w"] = stufaWOra();
  d["fonte_temp"] = tempRiserva ? "mill" : "timmerflotte";
  String firma; serializeJson(d, firma);
  firma += sProg;
  firma += String(limiteOn) + sogliaW + '/' + rientroW + (pausaLimiteAttiva() ? limDaOra : String());   // senza la fonte della misura
  firma += String(limRidottaOn) + millPotPct + '/' + potNormale + '/' + tempRiserva + '/' + stufaWOra() / 50 + '/' + pidOn + pidUsato + pidPct;
  firma += sCons;

  if (mqStatoCambiato) { mqStatoCambiato = false; mqForzaPubblica = true; }
  if (!mqForzaPubblica && firma == mqFirma && millis() - mqUltimaPubblicazione < 60000UL) return;
  mqForzaPubblica = false;
  mqFirma = firma;
  mqUltimaPubblicazione = millis();

  d["ora"] = oraAdesso();
  String sJson; serializeJson(d, sJson);
  auto pub = [](const char *nome, const String &v) { mqtt.publish(mqTopic(nome).c_str(), v.c_str(), true); };
  if (sTemp.length()) pub("temperatura", sTemp);
  if (sUmid.length()) pub("umidita", sUmid);
  pub("modo", sModo);
  pub("obiettivo", sObiettivo);
  pub("stufa", sStufa);
  pub("spenta", stufaSpenta ? "1" : "0");
  pub("limite", sLimite);
  pub("stufa_w", String(stufaWOra()));
  pub("pid", pidJson());
  pub("sostituita", sostituisci ? "1" : "0");
  pub("comfort", sComfort);
  pub("sonno", sSonno);
  pub("assente", sAssente);
  pub("auto", attivo ? "on" : "off");
  pub("prossimo", sProssimo);
  pub("programma", sProg);
  pub("antigelo", sAntigelo);
  pub("anticipo", anticipoOn ? "on" : "off");
  pub("velocita", sVelocita);
  pub("finestra_on", finestraOn ? "on" : "off");
  pub("finestra", finestraAttiva ? "1" : "0");
  pub("allarme_min", sAllarme);
  pub("consumo", sCons);
  pub("stato", sJson);
}

void mqRispondi(const String &testo) { mqtt.publish(mqTopic("risposta").c_str(), testo.c_str(), false); }

// Programma settimanale da JSON: ["00:00S 06:30C ...", ... 7 giorni Lun..Dom]
String mqImpostaProgramma(const String &json) {
  JsonDocument d;
  if (deserializeJson(d, json) || !d.is<JsonArray>() || d.size() != 7) return "Programma non valido: serve un array JSON di 7 giorni.";
  String giorni[7];
  for (int g = 0; g < 7; g++) {
    giorni[g] = d[g] | "";
    giorni[g].trim(); giorni[g].toUpperCase();
    if (!progValido(giorni[g])) return String("Programma di ") + GIORNI[g] + " non valido, non salvato.";
  }
  for (int g = 0; g < 7; g++) { prog[g] = giorni[g]; prefs.putString(("p" + String(g)).c_str(), giorni[g]); }
  erroreRisolto("Programma");
  ultimoPoll = 0;
  return "Programma salvato.";
}

void mqRicevuto(char *topic, byte *payload, unsigned int len) {
  String t(topic), v;
  v.reserve(len);
  for (unsigned int i = 0; i < len; i++) v += (char)payload[i];
  v.trim();
  String base = String(MQTT_BASE) + "/";
  if (!t.startsWith(base)) return;
  t.remove(0, base.length());
  Serial.printf("[MQTT] ricevuto %s\n", t.c_str());

  String risposta;
  comandoDaMqtt = true;
  if (t == "cmd") risposta = eseguiComando(v);
  else if (t == "set/modo") {
    String m = normalizzaComando(v);
    if (m == "comfort" || m == "sonno" || m == "assente" || m == "programma") risposta = eseguiComando(m);
    else if (m == "spento" || m == "spenta" || m == "off") risposta = cmdSpenta(true);
    else if (m == "acceso" || m == "accesa" || m == "on") risposta = cmdSpenta(false);
    else risposta = "Modo non valido: usa comfort, sonno, assente, programma o spento.";
  }
  else if (t == "set/comfort" || t == "set/sonno" || t == "set/assente") risposta = eseguiComando(t.substring(4) + " " + v);
  else if (t == "set/auto") {
    String a = normalizzaComando(v);
    risposta = (a == "on" || a == "off") ? eseguiComando("auto " + a) : "Valore non valido: usa on o off.";
  }
  else if (t == "set/programma") risposta = mqImpostaProgramma(v);
  else if (t == "set/antigelo") risposta = cmdAntigelo(v);
  else if (t == "set/anticipo") risposta = cmdAnticipo(v);
  else if (t == "set/finestra_on") risposta = cmdFinestra(v);
  else if (t == "set/prezzo") risposta = cmdPrezzo(v);
  else if (t == "set/allarme_min") risposta = cmdAllarme(v);
  else if (t == "set/limite_on") risposta = cmdLimiteOn(v);
  else if (t == "set/pid") risposta = cmdPid(v);
  else if (t == "set/potenza_pct") risposta = cmdPotenzaMax(v);
  else if (t == "set/soglia_w") risposta = cmdSoglia(v, false);
  else if (t == "set/rientro_w") risposta = cmdSoglia(v, true);
  else if (t == "set/consumi_giorno") risposta = cmdConsumiGiorno(v);
  else { comandoDaMqtt = false; return; }
  comandoDaMqtt = false;
  mqRispondi(risposta);
  mqForzaPubblica = true;
}

void mqFallito() {
  if (mqFallimenti == 0) mqPrimoFallimento = millis();
  mqFallimenti++;
  char tls[100] = "";
  mqClient.lastError(tls, sizeof(tls));
  mqMotivo = String(mqStatoTesto(mqtt.state())) + (tls[0] ? String(", TLS: ") + tls : String());
  Serial.printf("[MQTT] collegamento fallito: %s (di fila: %d, heap %u)\n", mqMotivo.c_str(), mqFallimenti, ESP.getFreeHeap());
  if (mqFallimenti >= MQ_SOGLIA_ERRORE) {
    unsigned long minuti = (millis() - mqPrimoFallimento) / 60000UL;
    segnalaErrore("MQTT", "MQTT non collegato da " +
                              (minuti < 1 ? String("meno di un minuto") : String(minuti) + (minuti == 1 ? " minuto" : " minuti")) +
                              " (" + mqMotivo + ")", true);
  }
}

void mqSetup() {
  if (!mqAbilitato()) return;
  mqClient.setCACert(MQTT_CA);
  mqClient.setHandshakeTimeout(8);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(1536);   // basta per stato (~550 byte) e programma; la storia va a flusso
  mqtt.setKeepAlive(60);
  mqtt.setSocketTimeout(5);
  mqtt.setCallback(mqRicevuto);
  String mac = WiFi.macAddress(); mac.replace(":", "");
  mqClientId = "stufa-camera-" + mac;
}

void mqDiagSeServe();   // piu' avanti

void mqLoop() {
  if (!mqAbilitato()) return;
  if (mqtt.connected()) { mqtt.loop(); mqPubblicaSeServe(); if (mqtt.connected()) mqDiagSeServe(); return; }
  if (mqUltimoTentativo && millis() - mqUltimoTentativo < mqAttesa()) return;
  struct tm t;
  if (!oraLocale(t)) { mqMotivo = "in attesa dell'ora esatta"; return; }   // serve per verificare il certificato
  mqUltimoTentativo = millis();
  mqClient.stop();
  String lwt = mqTopic("online");
  if (mqtt.connect(mqClientId.c_str(), mqUser.c_str(), mqPass.c_str(),
                   lwt.c_str(), 1, true, "0")) {
    if (mqFallimenti) Serial.printf("[MQTT] di nuovo collegato dopo %d tentativi falliti\n", mqFallimenti);
    else Serial.println("[MQTT] collegato");
    if (mqPrimaConnessione) mqPrimaConnessione = false; else mqRiconnessioni++;
    mqDiagUltima = 0; mqAggPubblica = true;
    mqFallimenti = 0; mqMotivo = "";
    erroreRisolto("MQTT");
    mqtt.publish(lwt.c_str(), "1", true);
    mqtt.subscribe(mqTopic("cmd").c_str(), 1);
    mqtt.subscribe(mqTopic("set/#").c_str(), 1);
    if (!prefs.isKey("r18Pul")) {   // una volta: toglie dal broker i topic retained di blocco bambini e vacanza (funzioni tolte)
      bool a = mqtt.publish(mqTopic("blocco").c_str(), "", true), b = mqtt.publish(mqTopic("vacanza").c_str(), "", true);
      if (a && b) prefs.putBool("r18Pul", true);
    }
    if (!prefs.isKey("presPul")) {   // una volta: toglie dal broker i vecchi topic retained della presenza (funzione rimossa)
      bool a = mqtt.publish(mqTopic("presenza").c_str(), "", true), b = mqtt.publish(mqTopic("presenza_on").c_str(), "", true);
      if (a && b) prefs.putBool("presPul", true);
    }
    mqForzaPubblica = true;
    mqStoriaDaPubblicare = true;
    cPubblicaGiorni = cPubblicaOre = cPubblicaAltri = true;
    mqPubblicaSeServe();
    if (mqtt.connected()) mqDiagSeServe();
  } else {
    mqFallito();
  }
}

// ---------------------------------------------------------------- OGNI MINUTO: storico, finestra, consumi, avvisi
unsigned long ultimoMinuto = 0, ultimoSalvataggio = 0;
unsigned long freddoDa = 0;
bool freddoAvvisato = false, millAvvisato = false, dgAvvisato = false;

// Numero del giorno locale (cambia a mezzanotte), 0 se l'ora non e' sincronizzata
long giornoLocale() {
  struct tm t;
  if (!oraLocale(t)) return 0;
  t.tm_hour = 12; t.tm_min = 0; t.tm_sec = 0; t.tm_isdst = -1;
  return (long)(mktime(&t) / 86400);
}

void consumiGiorno() {
  long g = giornoLocale();
  if (!g) return;
  if (eGiorno == 0) { eGiorno = g; consumiSalva(); return; }
  if (g != eGiorno) {   // mezzanotte (o riavvio in un altro giorno)
    whIeri = g == eGiorno + 1 ? whOggi : 0;
    whOggi = 0;
    eGiorno = g;
    consumiSalva();
    ultimoSalvataggio = millis();
  }
}

// ---------------------------------------------------------------- SETTIMANA (Lun-Dom, ora locale)
struct Settimana {
  uint16_t ver;
  bool precValida;
  int32_t lunedi;        // giornoLocale() del lunedi' della settimana in corso, 0 = non ancora noto
  double wh;             // energia della settimana
  uint32_t minScalda;    // minuti in cui la stufa scaldava
  double sommaT;         // somma delle temperature stanza (una al minuto)
  uint32_t nT;
  float tMin, tMax;
  double precWh;         // settimana precedente
  float precEur;
};
const uint16_t SETT_VER = 1;
Settimana sett = {SETT_VER, false, 0, 0, 0, 0, 0, NAN, NAN, 0, 0};
long ultimoResoconto = 0;   // giornoLocale() della domenica dell'ultimo resoconto inviato

bool cLeggi(const char *k, void *p, size_t n);
void cScrivi(const char *k, const void *p, size_t n);
// r19: settimana e storico a 10 minuti stanno nei file (come i consumi): in NVS i salvataggi a volte fallivano
void settSalva() { cScrivi("sett", &sett, sizeof(sett)); }

void settCarica() {
  Settimana s;
  if (cLeggi("sett", &s, sizeof(s)) && s.ver == SETT_VER) sett = s;
  ultimoResoconto = prefs.getLong("resDay", 0);
}

void settAzzera() { sett.wh = 0; sett.minScalda = 0; sett.sommaT = 0; sett.nT = 0; sett.tMin = sett.tMax = NAN; }

// Alla mezzanotte tra domenica e lunedi' (o dopo un riavvio in un'altra settimana) sposta la settimana in "precedente"
void settGiorno() {
  struct tm t;
  long g = giornoLocale();
  if (!g || !oraLocale(t)) return;
  long lun = g - (t.tm_wday + 6) % 7;
  if (sett.lunedi == 0) { sett.lunedi = lun; settSalva(); return; }
  if (lun == sett.lunedi) return;
  if (lun == sett.lunedi + 7) { sett.precWh = sett.wh; sett.precEur = sett.wh / 1000.0 * prezzo; sett.precValida = true; }
  else { sett.precWh = 0; sett.precEur = 0; sett.precValida = false; }
  settAzzera();
  sett.lunedi = lun;
  settSalva();
}

// ---------------------------------------------------------------- STORICO IN FLASH
struct StoriaSalvata {
  uint16_t ver, conta;
  int64_t ultimo;          // epoch del campione piu' recente
  int16_t temp[ST_N], obj[ST_N];
  uint8_t sc[ST_N];
};
const uint16_t STORIA_VER = 1;
bool stCaricato = false;     // lo storico salvato e' stato ricaricato (serve l'ora esatta)
StoriaSalvata stBuf;         // statico: niente 700 byte sullo stack
// potenza in una chiave a parte: cosi' lo storico salvato dalle versioni precedenti resta valido
struct StoriaPotenza { int64_t ultimo; uint16_t conta; uint8_t pw[ST_N]; };
StoriaPotenza stBufP;

void storiaSalva() {
  if (!stCaricato) return;   // non sovrascrivere lo storico salvato prima di averlo ricaricato
  stBuf.ver = STORIA_VER; stBuf.conta = stConta; stBuf.ultimo = stUltimo;
  for (int k = 0; k < stConta; k++) { int i = stIdx(k); stBuf.temp[k] = stTemp[i]; stBuf.obj[k] = stObj[i]; stBuf.sc[k] = stSc[i]; }
  cScrivi("storia", &stBuf, sizeof(stBuf));
  stBufP.ultimo = stUltimo; stBufP.conta = stConta;
  for (int k = 0; k < stConta; k++) stBufP.pw[k] = stPw[stIdx(k)];
  cScrivi("storiaP", &stBufP, sizeof(stBufP));
}

// Tiene solo i campioni delle ultime 24 ore; i buchi fino ad adesso li riempie stChiudi() con null.
void storiaCarica(time_t adesso) {
  stCaricato = true;
  if (!cLeggi("storia", &stBuf, sizeof(stBuf)) || stBuf.ver != STORIA_VER ||
      stBuf.conta > ST_N || stBuf.conta == 0)
    return;
  bool conPw = cLeggi("storiaP", &stBufP, sizeof(stBufP)) &&
               stBufP.ultimo == stBuf.ultimo && stBufP.conta == stBuf.conta;
  int tenuti = 0;
  for (int k = 0; k < stBuf.conta; k++) {
    time_t tk = (time_t)(stBuf.ultimo - (int64_t)(stBuf.conta - 1 - k) * ST_PASSO);
    if (tk <= adesso - 86400 || tk > adesso) continue;
    stAggiungi(stBuf.temp[k], stBuf.obj[k], stBuf.sc[k], conPw ? stBufP.pw[k] : 255);
    tenuti++;
  }
  if (tenuti) { stUltimo = (time_t)stBuf.ultimo; mqStoriaDaPubblicare = true; }
  Serial.printf("[STORICO] ricaricati %d campioni su %d\n", tenuti, stBuf.conta);
}

// Salva storico, consumi e settimana (ogni 30 minuti e prima di un riavvio comandato o OTA)
void salvaTutto() {
  consumiSalva();
  consumiSalvaGiorni(); consumiSalvaOre();
  static float tenSalvata = -1;
  if (fabsf(pidTenuta18 - tenSalvata) >= 2) { tenSalvata = pidTenuta18; prefs.putFloat("pidT18", pidTenuta18); }
  storiaSalva();
  settSalva();
  ultimoSalvataggio = millis();
  Serial.println("[FLASH] dati salvati");
}

void finestraFine(const char *motivo) {
  finestraAttiva = false;
  for (float &x : letture) x = NAN;
  Serial.printf("[FINESTRA] fine (%s)\n", motivo);
  tgAvvisa("Finestra: fine della pausa (" + (isnan(tempStanza) ? String("--") : String(tempStanza, 1)) +
           " °C), la stufa riprende il controllo normale.");
  ultimoPoll = 0;
}

// Mill assente: dopo 5 minuti avviso e nuova connessione Wi-Fi; dopo 10 minuti un riavvio, ma solo se l'ESP32 e' acceso
// da almeno 6 ore: se il guasto e' nella rete di casa riavviare di continuo non serve.
void riavvioDiSicurezza(const String &causa);
void millControllo() {
  static bool ricollegato = false, riavvioValutato = false;
  unsigned long da = millis() - millVistaMs;   // mai vista: conta dall'avvio
  if (millVistaMs && da < 120000UL) {
    if (millAvvisato) tgAvvisa("Stufa Mill di nuovo raggiungibile: torno a comandarla.");
    if (millAvvisato || ricollegato) { millConfigOk = false; ultimoInvioMill = millis() - 600000UL; ultimoPoll = 0; }   // rilegge la potenza e rimanda l'obiettivo
    millAvvisato = ricollegato = riavvioValutato = false;
    return;
  }
  if (da < 300000UL) return;
  if (!millAvvisato) {
    millAvvisato = true;
    tgAvvisa("Attenzione: non riesco a comandare la stufa Mill da 5 minuti. Resta sull'ultimo comando ricevuto. Provo a ricollegare il Wi-Fi.");
  }
  if (!ricollegato) { ricollegato = true; Serial.println("[MILL] assente: ricollego il Wi-Fi"); WiFi.reconnect(); return; }
  if (da >= 600000UL && !riavvioValutato) {
    riavvioValutato = true;
    if (millis() > 6UL * 3600000UL) riavvioDiSicurezza("stufa Mill non raggiungibile da 10 minuti");
    else tgAvvisa("La stufa Mill ancora non risponde. Se il termometro funziona, controlla il router: gli apparecchi Wi-Fi potrebbero non vedersi tra loro.");
  }
}

// ---------------------------------------------------------------- CONSUMI PER GIORNO E PER ORA (in flash)
// Giorni: Wh degli ultimi 62 giorni (0xFFFF = nessun dato). Ore: Wh per ora degli ultimi 31 giorni.
// Gli indici sono giornoLocale() (un numero per giorno). Salvati a ogni cambio d'ora e con salvaTutto().
const int CG_N = 62, CO_N = 31;
const uint16_t C_NULLO = 0xFFFF;
struct ConsGiorni { uint16_t ver; int32_t ultimo; uint16_t wh[CG_N]; };   // wh[i] = giorno (ultimo - CG_N + 1 + i)
struct ConsOre { uint16_t ver; int32_t giorno[CO_N]; uint16_t wh[CO_N][24]; };   // riga = giorno % CO_N
ConsGiorni cGiorni;
ConsOre cOre;
bool cCaricati = false, cPubblicaGiorni = false, cPubblicaOre = false, cPubblicaAltri = false, riepilogoOn = true;
long cOreRichiesto = 0; unsigned long cOreRichiestoMs = 0;   // giorno chiesto con set/consumi_giorno
int cUltimaOra = -1;
float cOraAcc = 0;   // Wh dell'ora in corso non ancora interi

// r17: gli storici dei consumi stanno in file (partizione spiffs, LittleFS), non piu' in NVS:
// con la r16 l'NVS era pieno e i salvataggi fallivano senza errore. Al primo avvio i dati in NVS vengono spostati.
bool fsOk = false, fsProvato = false;
String salvaErr;   // ultimo salvataggio non riuscito (diagnostica)
bool fsMonta() { if (!fsProvato) { fsProvato = true; fsOk = LittleFS.begin(true); if (!fsOk) salvaErr = "LittleFS non montato"; } return fsOk; }
bool cLeggi(const char *k, void *p, size_t n) {
  if (fsMonta()) {
    String nome = String("/") + k;
    if (LittleFS.exists(nome)) { File f = LittleFS.open(nome, "r"); size_t r = f ? f.read((uint8_t *)p, n) : 0; if (f) f.close(); return r == n; }
  }
  if (prefs.isKey(k)) {   // dati della r15/r16 in NVS: li legge, poi li sposta nel file
    bool ok = prefs.getBytes(k, p, n) == n;
    if (ok && fsOk) { File f = LittleFS.open(String("/") + k, "w"); if (f) { bool scritto = f.write((const uint8_t *)p, n) == n; f.close(); if (scritto) prefs.remove(k); } }
    return ok;
  }
  return false;
}
void cScrivi(const char *k, const void *p, size_t n) {
  if (!fsMonta()) return;
  File f = LittleFS.open(String("/") + k, "w");
  bool ok = f && f.write((const uint8_t *)p, n) == n;
  if (f) f.close();
  if (!ok) salvaErr = String("file ") + k + " non salvato";
}

// r16: finestre di 31 giorni (l'ultima riga = oggi) per fasce, casa e meteo
template <int K> struct Fin31 {
  uint16_t ver; int32_t ultimo; uint16_t v[31][K];
  void azzera(long g) { ver = 1; ultimo = g; for (auto &r : v) for (auto &x : r) x = C_NULLO; }
  void avanza(long g) {
    if (ultimo == 0 || g - ultimo >= 31 || g < ultimo - 31) { azzera(g); return; }
    while (ultimo < g) { memmove(v, v + 1, sizeof(v) - sizeof(v[0])); for (auto &x : v[30]) x = C_NULLO; ultimo++; }
  }
  uint16_t *riga(long g) { long i = g - (ultimo - 30); return i >= 0 && i < 31 ? v[i] : nullptr; }
  void carica(const char *k, long g) { if (!cLeggi(k, this, sizeof(*this)) || ver != 1) azzera(g); avanza(g); }
  void salva(const char *k) { cScrivi(k, this, sizeof(*this)); }
};
Fin31<4> cFasce;   // Wh in Comfort, Sonno, Assente, altro (spenta o controllo spento)
Fin31<2> cCasa;    // Wh della casa (dal contatore del misuratore), minuti con il misuratore raggiungibile
Fin31<3> cMeteo;   // temperatura esterna media, minima, massima (decimi di grado + 1000)
float fasciaAcc[4] = {0, 0, 0, 0};
long casaContPrec = -1;   // ultimo valore del contatore della casa (scatti da 10 Wh), salvato ogni ora
String meteoLuogo; float meteoLat = NAN, meteoLon = NAN, meteoOra = NAN;
bool meteoDaLeggere = true; unsigned long meteoProvaMs = 0; String meteoErr;
void meteoLeggi();
String dataDiGiorno(long g);
long giornoDiData(const String &s);
long consumiGiornoWh(long g, long oggi);

void consumiSalvaGiorni() {
  if (!cCaricati) return;
  cScrivi("cGiorni", &cGiorni, sizeof(cGiorni));
  cFasce.salva("cFasce"); cCasa.salva("cCasa"); cMeteo.salva("cMeteo");
  if (casaContPrec >= 0) prefs.putLong("cCont", casaContPrec);
}

void consumiSalvaOre() { if (cCaricati) cScrivi("cOre", &cOre, sizeof(cOre)); }

// Sposta la finestra dei giorni fino a g (i giorni saltati restano senza dati)
void cgAvanza(long g) {
  if (cGiorni.ultimo == 0 || g - cGiorni.ultimo >= CG_N || g < cGiorni.ultimo - CG_N) {
    for (auto &x : cGiorni.wh) x = C_NULLO;
    cGiorni.ultimo = g; return;
  }
  while (cGiorni.ultimo < g) { memmove(cGiorni.wh, cGiorni.wh + 1, (CG_N - 1) * 2); cGiorni.wh[CG_N - 1] = C_NULLO; cGiorni.ultimo++; }
}
uint16_t *cgCella(long g) { long i = g - (cGiorni.ultimo - CG_N + 1); return i >= 0 && i < CG_N ? &cGiorni.wh[i] : nullptr; }
uint16_t *coRiga(long g, bool crea) {
  int r = (int)(((g % CO_N) + CO_N) % CO_N);
  if (cOre.giorno[r] != g) { if (!crea) return nullptr; cOre.giorno[r] = g; for (auto &x : cOre.wh[r]) x = C_NULLO; }
  return cOre.wh[r];
}

void consumiCarica(long oggi) {
  cCaricati = true;
  if (!cLeggi("cGiorni", &cGiorni, sizeof(cGiorni)) || cGiorni.ver != 1) {
    cGiorni.ver = 1; cGiorni.ultimo = 0; cgAvanza(oggi);
    if (eGiorno == oggi && whIeri > 0) *cgCella(oggi - 1) = (uint16_t)min(lround(whIeri), 65000L);   // dalla versione precedente
  }
  if (!cLeggi("cOre", &cOre, sizeof(cOre)) || cOre.ver != 1) {
    cOre.ver = 1; for (auto &g : cOre.giorno) g = 0;
  }
  cgAvanza(oggi);
  cFasce.carica("cFasce", oggi); cCasa.carica("cCasa", oggi); cMeteo.carica("cMeteo", oggi);
  if (casaContPrec < 0) casaContPrec = prefs.getLong("cCont", -1);
  meteoLuogo = prefs.getString("metNome", "");
  if (prefs.isKey("metLat")) { meteoLat = prefs.getFloat("metLat", NAN); meteoLon = prefs.getFloat("metLon", NAN); }
  cPubblicaGiorni = cPubblicaOre = cPubblicaAltri = true;
}

// Aggiunge l'energia misurata (Wh) all'ora e al giorno in corso
void consumiAggiungi(double inc) {
  struct tm t; long g = giornoLocale();
  if (!g || !oraLocale(t) || inc <= 0) return;
  if (!cCaricati) consumiCarica(g);
  cgAvanza(g);
  uint16_t *r = coRiga(g, true);
  cOraAcc += inc;
  int intero = (int)cOraAcc; cOraAcc -= intero;
  if (intero > 0) r[t.tm_hour] = (uint16_t)min((r[t.tm_hour] == C_NULLO ? 0 : r[t.tm_hour]) + intero, 65000);
  // fascia in corso: quella del programma o della sostituzione; "altro" se spenta o col controllo spento
  char m = modoAttuale();
  int f = (stufaSpenta || !attivo) ? 3 : m == 'C' ? 0 : m == 'S' ? 1 : 2;
  cFasce.avanza(g);
  if (uint16_t *rf = cFasce.riga(g)) {
    fasciaAcc[f] += inc; int fi = (int)fasciaAcc[f]; fasciaAcc[f] -= fi;
    for (int k = 0; k < 4; k++) if (rf[k] == C_NULLO) rf[k] = 0;
    if (fi > 0) rf[f] = (uint16_t)min(rf[f] + fi, 65000);
  }
}

// Contatore di energia della casa (scatti da 10 Wh): la differenza va al giorno in corso, anche dopo un buco
void casaContatore(long e) {
  long g = giornoLocale();
  if (!g || !cCaricati) { if (casaContPrec < 0) casaContPrec = e; return; }
  if (casaContPrec >= 0 && e >= casaContPrec && e - casaContPrec < 3000) {
    cCasa.avanza(g);
    if (uint16_t *r = cCasa.riga(g)) r[0] = (uint16_t)min((r[0] == C_NULLO ? 0 : r[0]) + (e - casaContPrec) * 10, 65000L);
  }
  casaContPrec = e;
}

void scriviKwh(Print &o, long wh) { if (wh < 0) o.print("null"); else o.print(wh / 1000.0, 2); }
long casaGiornoWh(long g, long oggi, bool &parziale) {   // -1 se il misuratore e' mancato per buona parte del giorno
  uint16_t *r = cCasa.riga(g); parziale = true;
  if (!r || r[0] == C_NULLO || r[1] == C_NULLO) return -1;
  struct tm t; int trascorsi = 1440;
  if (g == oggi && oraLocale(t)) trascorsi = max(1, t.tm_hour * 60 + t.tm_min);
  if (r[1] < trascorsi / 2) return -1;
  parziale = r[1] < trascorsi * 95 / 100;
  return r[0];
}
float meteoValore(long g, int k) { uint16_t *r = cMeteo.riga(g); return r && r[k] != C_NULLO ? (r[k] - 1000) / 10.0f : NAN; }

void consumiAltriScrivi(Print &o, int quale, long oggi) {
  long g0 = oggi - 30;
  o.print("{\"t0\":\""); o.print(dataDiGiorno(g0)); o.print('"');
  if (quale == 0) {          // fasce
    const char *nomi[4] = {"c", "s", "a", "x"};
    for (int k = 0; k < 4; k++) {
      o.print(",\""); o.print(nomi[k]); o.print("\":[");
      for (int i = 0; i < 31; i++) { if (i) o.print(','); uint16_t *r = cFasce.riga(g0 + i); scriviKwh(o, r && r[k] != C_NULLO ? r[k] : -1); }
      o.print(']');
    }
  } else if (quale == 1) {   // casa
    o.print(",\"kwh\":[");
    for (int i = 0; i < 31; i++) { bool p; if (i) o.print(','); scriviKwh(o, casaGiornoWh(g0 + i, oggi, p)); }
    o.print("],\"parziale\":[");
    for (int i = 0; i < 31; i++) { bool p; if (i) o.print(','); long w = casaGiornoWh(g0 + i, oggi, p); o.print(w >= 0 && p ? 1 : 0); }
    o.print(']');
  } else {                   // meteo
    const char *nomi[3] = {"tmed", "tmin", "tmax"};
    for (int k = 0; k < 3; k++) {
      o.print(",\""); o.print(nomi[k]); o.print("\":[");
      for (int i = 0; i < 31; i++) { if (i) o.print(','); float v = meteoValore(g0 + i, k); if (isnan(v)) o.print("null"); else o.print(v, 1); }
      o.print(']');
    }
    o.print(",\"ora\":"); if (isnan(meteoOra)) o.print("null"); else o.print(meteoOra, 1);
    o.print(",\"luogo\":\""); o.print(meteoLuogo); o.print('"');
  }
  o.print('}');
}

// Wh di un giorno: oggi = whOggi; prima dalla finestra dei giorni (-1 = nessun dato)
long consumiGiornoWh(long g, long oggi) {
  if (g == oggi && eGiorno == oggi) return lround(whOggi);
  uint16_t *c = cgCella(g); return c && *c != C_NULLO ? *c : -1;
}
long consumiOreWh(long g, int h0, int h1) {   // somma delle ore [h0, h1) del giorno g, -1 se nessun dato
  uint16_t *r = coRiga(g, false); if (!r) return -1;
  long s = 0; bool qualcuno = false;
  for (int h = h0; h < h1; h++) if (r[h] != C_NULLO) { s += r[h]; qualcuno = true; }
  return qualcuno ? s : -1;
}

String dataDiGiorno(long g) {   // giornoLocale() -> "AAAA-MM-GG"
  time_t x = (time_t)g * 86400 + 43200; struct tm t; localtime_r(&x, &t);
  char b[12]; strftime(b, sizeof(b), "%Y-%m-%d", &t); return String(b);
}
long giornoDiData(const String &s) {   // "AAAA-MM-GG" -> giornoLocale(), 0 se non valida
  int y, m, d;
  if (s.length() != 10 || sscanf(s.c_str(), "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
  struct tm t = {}; t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12; t.tm_isdst = -1;
  return (long)(mktime(&t) / 86400);
}

// {"t0":"AAAA-MM-GG","kwh":[...62...],"eur":[...62...],"prezzo":0.33}, scritto a pezzi
void consumiGiorniScrivi(Print &o, long oggi) {
  o.print("{\"t0\":\""); o.print(dataDiGiorno(oggi - CG_N + 1)); o.print("\",\"kwh\":[");
  for (int k = 0; k < CG_N; k++) { if (k) o.print(','); long w = consumiGiornoWh(oggi - CG_N + 1 + k, oggi); if (w < 0) o.print("null"); else o.print(w / 1000.0, 2); }
  o.print("],\"eur\":[");
  for (int k = 0; k < CG_N; k++) { if (k) o.print(','); long w = consumiGiornoWh(oggi - CG_N + 1 + k, oggi); if (w < 0) o.print("null"); else o.print(w / 1000.0 * prezzo, 2); }
  o.print("],\"prezzo\":"); o.print(prezzo, 3); o.print('}');
}

bool mqPubblicaFlusso(const char *nome, const std::function<void(Print &)> &scrivi) {
  ContaPrint conta; scrivi(conta);
  String t = mqTopic(nome);
  if (!mqtt.beginPublish(t.c_str(), conta.n, true)) return false;
  BloccoPrint b([](const uint8_t *p, size_t n) { mqtt.write(p, n); });
  scrivi(b); b.svuota();
  return mqtt.endPublish();
}

void consumiPubblica() {
  long oggi = giornoLocale();
  if (!oggi || !mqtt.connected()) return;
  if (!cCaricati) consumiCarica(oggi);
  cgAvanza(oggi);
  if (cPubblicaGiorni && mqPubblicaFlusso("consumi_giorni", [&](Print &o) { consumiGiorniScrivi(o, oggi); })) cPubblicaGiorni = false;
  if (cPubblicaOre) {
    long g = cOreRichiesto ? cOreRichiesto : oggi;
    uint16_t *r = coRiga(g, false);
    char b[220]; int n = snprintf(b, sizeof(b), "{\"d\":\"%s\",\"wh\":[", dataDiGiorno(g).c_str());
    for (int h = 0; h < 24; h++) n += snprintf(b + n, sizeof(b) - n, h ? ",%s" : "%s", r && r[h] != C_NULLO ? String(r[h]).c_str() : "null");
    snprintf(b + n, sizeof(b) - n, "]}");
    if (mqtt.publish(mqTopic("consumi_ore").c_str(), b, true)) cPubblicaOre = false;
  }
  if (cPubblicaAltri) {
    bool ok = mqPubblicaFlusso("consumi_fasce", [&](Print &o) { consumiAltriScrivi(o, 0, oggi); }) &&
              mqPubblicaFlusso("consumi_casa", [&](Print &o) { consumiAltriScrivi(o, 1, oggi); });
    if (ok && !isnan(meteoLat)) ok = mqPubblicaFlusso("meteo", [&](Print &o) { consumiAltriScrivi(o, 2, oggi); });
    if (ok) cPubblicaAltri = false;
  }
}

String cmdConsumiGiorno(const String &v) {
  long g = giornoDiData(v), oggi = giornoLocale();
  if (!g || !oggi) return esito(false, "Data non valida: usa AAAA-MM-GG.");
  if (g > oggi || g <= oggi - CO_N) return esito(false, "Il dettaglio per ora c'è solo per gli ultimi " + String(CO_N) + " giorni.");
  cOreRichiesto = g == oggi ? 0 : g; cOreRichiestoMs = millis(); cPubblicaOre = true;
  return esito(true, "Dettaglio per ora del " + dataIt(dataDiGiorno(g)) + " pubblicato su consumi_ore.");
}

String euro(long wh) { return String(wh / 1000.0 * prezzo, 2) + " €"; }
String kwhEur(long wh) { return wh < 0 ? String("nessun dato") : String(wh / 1000.0, 2) + " kWh (" + euro(wh) + ")"; }

String testoRiepilogo() {
  long oggi = giornoLocale(); struct tm t;
  if (!oggi || !oraLocale(t)) return "Consumi: ora non ancora sincronizzata, riprova tra poco.";
  if (!cCaricati) consumiCarica(oggi);
  cgAvanza(oggi);
  // notte: dalle 22:00 di ieri alle 7:00 di oggi
  long a = consumiOreWh(oggi - 1, 22, 24), b = consumiOreWh(oggi, 0, 7);
  long notte = a < 0 && b < 0 ? -1 : max(a, 0L) + max(b, 0L);
  // mese: dal primo del mese a oggi; stima = media per giorno trascorso (oggi in proporzione all'ora) x giorni del mese
  int giorniMese = (t.tm_mon == 1) ? ((t.tm_year % 4 == 0) ? 29 : 28) : (t.tm_mon == 3 || t.tm_mon == 5 || t.tm_mon == 8 || t.tm_mon == 10) ? 30 : 31;
  long mese = 0; float trascorsi = 0;
  for (int d = 1; d <= t.tm_mday; d++) {
    long w = consumiGiornoWh(oggi - (t.tm_mday - d), oggi);
    if (w < 0) continue;
    mese += w;
    trascorsi += d == t.tm_mday ? (t.tm_hour * 60 + t.tm_min) / 1440.0f : 1.0f;
  }
  String s = "Consumi della stufa\nNotte (22-7): " + kwhEur(notte) +
             "\nOggi finora: " + kwhEur(lround(whOggi)) +
             "\nIeri: " + kwhEur(consumiGiornoWh(oggi - 1, oggi)) +
             "\nMese finora: " + kwhEur(mese);
  if (trascorsi >= 1.0f) s += "\nStima a fine mese: " + kwhEur(lround(mese / trascorsi * giorniMese));
  else s += "\nStima a fine mese: tra qualche giorno";
  if (trascorsi < t.tm_mday - 0.5f) s += "\n(stima sui giorni con dati: alcuni giorni del mese mancano)";
  bool parz; long casaIeri = casaGiornoWh(oggi - 1, oggi, parz), stufaIeri = consumiGiornoWh(oggi - 1, oggi);
  if (casaIeri > 0 && stufaIeri >= 0)
    s += "\nQuota della stufa sulla casa ieri: " + String(lround(stufaIeri * 100.0 / casaIeri)) + " % (casa " + String(casaIeri / 1000.0, 1) + " kWh" + (parz ? ", dati parziali)" : ")");
  float tm = meteoValore(oggi - 1, 0);
  if (!isnan(tm)) s += "\nTemperatura esterna ieri: media " + String(tm, 1) + " °C (min " + String(meteoValore(oggi - 1, 1), 1) + ", max " + String(meteoValore(oggi - 1, 2), 1) + ")";
  s += "\nPrezzo " + String(prezzo, 3) + " €/kWh, energia stimata dalla potenza della stufa";
  return s;
}

String cmdRiepilogo(String v) {
  v.trim(); v.toLowerCase();
  if (v == "prova") { bool ok = tgOwner.length() && tgInvia(tgOwner, testoRiepilogo()); return esito(ok, ok ? "Riepilogo inviato su Telegram." : "Invio su Telegram non riuscito."); }
  if (v != "on" && v != "off") return String("Riepilogo del mattino ") + (riepilogoOn ? "attivo" : "spento") + ": usa riepilogo on o riepilogo off.";
  riepilogoOn = v == "on"; prefs.putBool("riepOn", riepilogoOn);
  return esito(true, riepilogoOn ? "Riepilogo dei consumi attivo: ogni mattina alle 10 su Telegram." : "Riepilogo del mattino spento.");
}

// Ogni minuto: cambio d'ora (salva e pubblica), ritorno a oggi del dettaglio orario, meteo, riepilogo delle 10
String panicInfo();
void consumiOraLoop() {
  struct tm t; long g = giornoLocale();
  if (!g || !oraLocale(t)) return;
  if (!cCaricati) consumiCarica(g);
  cgAvanza(g);
  if (uint16_t *c = cgCella(g)) if (eGiorno == g) *c = (uint16_t)min(lround(whOggi), 65000L);
  if (t.tm_hour != cUltimaOra) {
    if (cUltimaOra >= 0) { consumiSalvaGiorni(); consumiSalvaOre(); }
    cUltimaOra = t.tm_hour;
    meteoDaLeggere = true; meteoProvaMs = 0;
    cOreRichiesto = 0; cPubblicaGiorni = cPubblicaOre = cPubblicaAltri = true;
  }
  if (cOreRichiesto && millis() - cOreRichiestoMs > 600000UL) { cOreRichiesto = 0; cPubblicaOre = true; }
  // minuti con il misuratore raggiungibile (per sapere se il consumo della casa del giorno e' affidabile)
  cCasa.avanza(g);
  if (uint16_t *rc = cCasa.riga(g)) if (casaValida()) { if (rc[0] == C_NULLO) rc[0] = 0; rc[1] = rc[1] == C_NULLO ? 1 : rc[1] + 1; }
  if (!isnan(meteoLat) && meteoDaLeggere && (!meteoProvaMs || millis() - meteoProvaMs > 600000UL) && WiFi.status() == WL_CONNECTED) meteoLeggi();
  if (cPubblicaGiorni || cPubblicaOre) consumiPubblica();
  static long riepInviato = -1;
  if (riepInviato < 0) riepInviato = prefs.getLong("riepDay", 0);
  if (riepilogoOn && tgOwner.length() && riepInviato != g && t.tm_hour >= 10 && t.tm_hour < 14) {
    if (tgInvia(tgOwner, testoRiepilogo())) { riepInviato = g; prefs.putLong("riepDay", g); }
  }
}
void campiona() {
  bool fresca = ultimaLettura && millis() - ultimaLettura < 180000UL && !isnan(tempStanza);

  // --- finestra aperta (letture al minuto)
  lettureIdx = (lettureIdx + 1) % 11;
  letture[lettureIdx] = fresca ? tempStanza : NAN;
  if (finestraAttiva && (millis() - finestraInizio >= FINESTRA_MS || !finestraOn || !attivo || inSicura))
    finestraFine(millis() - finestraInizio >= FINESTRA_MS ? "20 minuti passati" : "disattivata");
  if (!finestraAttiva && finestraOn && attivo && !stufaSpenta && !inSicura && fresca) {
    float massimo = NAN;
    for (int i = 0; i < 11; i++)
      if (i != lettureIdx && !isnan(letture[i]) && (isnan(massimo) || letture[i] > massimo)) massimo = letture[i];
    if (!isnan(massimo) && massimo - tempStanza >= 1.0f) {
      finestraAttiva = true;
      finestraInizio = millis();
      Serial.printf("[FINESTRA] calo di %.1f °C in 10 minuti\n", massimo - tempStanza);
      tgAvvisa("Finestra aperta? La stanza è scesa da " + String(massimo, 1) + " a " + String(tempStanza, 1) +
               " °C in 10 minuti: stufa in pausa per 20 minuti.");
      ultimoPoll = 0;
    }
  }

  // --- consumi: potenza della Mill integrata nel tempo, solo quando la stufa non e' in pausa
  consumiGiorno();
  settGiorno();
  bool ok = millLeggiStato();
  if (ok) millConfigura();
  bool inPausa = stato == RIPOSO || stato == FINESTRA;
  float w = 0;
  if (ok && !inPausa)
    w = potenzaMill;   // current_power e' gia' la potenza effettiva (750 W al 50 %): non va moltiplicata per il segnale
  // r19: se la Mill non risponde (fino a 2 ore) continua a scaldare con l'ultima impostazione: si conta con l'ultima potenza letta
  // solo se stava scaldando e la stanza non e' sopra l'obiettivo
  static unsigned long ultimoConto = 0;
  bool stima = !ok && stato == RISCALDA && millUltimaMisura && millis() - millUltimaMisura < 7200000UL &&
               !isnan(tempStanza) && tempStanza <= obiettivo();
  if (stima) w = potenzaMill;
  potenzaUtile = w;
  if (ok || stima) {
    if (ultimoConto) {
      double inc = w * (min(millis() - ultimoConto, 180000UL) / 3600000.0);
      whOggi += inc;
      sett.wh += inc;
      consumiAggiungi(inc);
      if (stima) millStimaWh += inc;
    }
    ultimoConto = millis();
  }
  if (ok) millUltimaMisura = millis();
  // --- velocita' di salita della stanza (stufa che scalda davvero, senza riduzioni)
  if (attivo) velocitaMisura(millVistaMs && millis() - millVistaMs < 180000UL && fresca && !tempRiserva && stato == RISCALDA && !limRidottaOn, tempStanza, obiettivo());

  // --- settimana: minuti di riscaldamento e temperatura stanza
  if (stato == RISCALDA) sett.minScalda++;
  if (fresca) {
    sett.sommaT += tempStanza; sett.nT++;
    if (isnan(sett.tMin) || tempStanza < sett.tMin) sett.tMin = tempStanza;
    if (isnan(sett.tMax) || tempStanza > sett.tMax) sett.tMax = tempStanza;
  }
  // scrittura in flash al massimo ogni 30 minuti (usura)
  if (millis() - ultimoSalvataggio >= 30 * 60000UL) salvaTutto();
  consumiOraLoop();

  // --- storico ogni 10 minuti
  time_t adesso = time(nullptr);
  if (adesso > 1700000000) {
    if (!stCaricato) storiaCarica(adesso);   // prima volta con l'ora esatta: ricarica lo storico salvato
    time_t slot = adesso - adesso % ST_PASSO;
    if (slot != accSlot) {
      stChiudi();
      accSlot = slot; accT = accO = 0; accNT = accNO = accMin = accRisc = 0; accP = 0; accNP = 0;
    }
    if (ok) { accP += w; accNP++; }
    accMin++;
    if (stato == RISCALDA) accRisc++;
    if (fresca) { accT += tempStanza; accNT++; }
    if (attivo) { accO += obiettivo(); accNO++; }
  }

  // --- avvisi
  if (fresca && tempStanza < allarmeMin) {
    if (!freddoDa) freddoDa = millis();
    if (!freddoAvvisato && millis() - freddoDa >= 10 * 60000UL) {
      freddoAvvisato = true;
      tgAvvisa("Attenzione: la stanza è a " + String(tempStanza, 1) + " °C, sotto " + String(allarmeMin, 1) + " °C da più di 10 minuti.");
    }
  } else if (fresca) {
    freddoDa = 0;
    if (freddoAvvisato && tempStanza >= allarmeMin + 1.0f) freddoAvvisato = false;
  }
  millControllo();
  // se il controllo automatico e' acceso ed e' gia' partito l'avviso della modalita' sicura, non lo ripete
  if (!token.isEmpty()) {
    // avviso solo dopo 10 minuti di fila senza nessuna lettura riuscita, e al massimo uno all'ora
    static unsigned long dgUltimoAvviso = 0;
    if (!dgAvvisato && !(attivo && inSicura) && millis() - dgUltimoOk > 10 * 60000UL &&
        (dgUltimoAvviso == 0 || millis() - dgUltimoAvviso > 3600000UL)) {
      dgAvvisato = true;
      dgUltimoAvviso = millis();
      tgAvvisa("Attenzione: l'hub DIRIGERA (termometro) non risponde da più di 10 minuti.");
    } else if (dgAvvisato && millis() - dgUltimoOk < 120000UL) {
      dgAvvisato = false;
      tgAvvisa("Hub DIRIGERA di nuovo raggiungibile.");
    }
  }
  // MQTT scollegato a lungo mentre il Wi-Fi c'e' (campiona() gira solo con il Wi-Fi collegato)
  if (mqAbilitato()) {
    if (mqtt.connected()) {
      mqDisconnessoDa = 0;
      if (mqAvvisato) { mqAvvisato = false; tgAvvisa("MQTT di nuovo collegato: l'app da remoto funziona."); }
    } else {
      if (!mqDisconnessoDa) mqDisconnessoDa = millis();
      if (!mqAvvisato && millis() - mqDisconnessoDa > 30 * 60000UL) {
        mqAvvisato = true;
        tgAvvisa("Attenzione: MQTT non collegato da più di 30 minuti (" + mqMotivo + "): l'app da remoto non riceve dati.");
      }
    }
  }
  // resoconto settimanale: domenica dalle 20:00, una sola volta (anche con riavvii)
  struct tm t;
  if (tgOwner.length() && oraLocale(t) && t.tm_wday == 0 && t.tm_hour >= 20) {
    long g = giornoLocale();
    if (g && ultimoResoconto != g && tgInvia(tgOwner, testoResoconto())) {
      ultimoResoconto = g;
      prefs.putLong("resDay", g);
    }
  }
}

const char *motivoReset() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "accensione o mancanza di corrente";
    case ESP_RST_EXT:       return "reset esterno";
    case ESP_RST_SW:        return "riavvio software (es. aggiornamento OTA)";
    case ESP_RST_PANIC:     return "errore del programma (panic)";
    case ESP_RST_INT_WDT:   return "watchdog (interrupt)";
    case ESP_RST_TASK_WDT:  return "watchdog (task bloccato)";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "risveglio da deep sleep";
    case ESP_RST_BROWNOUT:  return "calo di tensione (brownout)";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "altro";
  }
}

// ---------------------------------------------------------------- DIAGNOSTICA
bool millOk() { return millVistaMs && millis() - millVistaMs < 180000UL; }
bool dirigeraOk() { return dgUltimoOk && millis() - dgUltimoOk < max(180000UL, POLL_SECONDI * 3000UL); }
String ultimoErroreTesto() { return ultimoErrore.length() ? erroreParte + ": " + ultimoErrore : String(); }
unsigned long ultimoErroreEta() { return ultimoErrore.length() ? (millis() - erroreMs) / 1000UL : 0; }

void diagJson(JsonDocument &d) {
  d["ver"] = FW_VERSION;
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["uptime_s"] = millis() / 1000UL;
  d["heap_free"] = ESP.getFreeHeap();
  d["heap_min"] = ESP.getMinFreeHeap();
  d["reset"] = motivoReset();
  d["mill_ok"] = millOk();
  d["mill_assente_s"] = millOk() ? 0UL : (millis() - millVistaMs) / 1000UL;
  d["heap_max_block"] = ESP.getMaxAllocHeap();
  d["dirigera_ok"] = dirigeraOk();
  dgAzzeraSeNuovoGiorno();
  d["dirigera_err_oggi"] = dgErrOggi;
  d["dirigera_perse_oggi"] = dgPerseOggi;
  d["dirigera_ultimo_err"] = dgUltimoErr;
  d["casa_w"] = casaValida() ? casaW : -1;
  d["misuratore"] = tyStato;
  d["limite_pausa"] = pausaLimiteAttiva() ? 1 : 0;
  d["fonte_temp"] = tempRiserva ? "mill" : "timmerflotte";
  d["mill_temp"] = isnan(millTemp) ? -99.0f : roundf(millTemp * 10) / 10;
  d["mill_potenza_pct"] = millPotPct;
  d["pid_on"] = pidOn ? 1 : 0;
  d["pid_pct"] = pidPct;
  d["pid_uscita"] = isnan(pidUscita) ? -1 : lroundf(pidUscita);
  d["pid_err"] = isnan(pidErr) ? 0 : roundf(pidErr * 100) / 100;
  d["mqtt_reconnects"] = mqRiconnessioni;
  d["last_err"] = ultimoErroreTesto();
  d["last_err_age_s"] = ultimoErroreEta();
  d["panic"] = panicInfo();
  nvs_stats_t ns; if (nvs_get_stats(NULL, &ns) == ESP_OK) { d["nvs_liberi"] = ns.free_entries; d["nvs_totali"] = ns.total_entries; }
  if (fsOk) d["file_kb_liberi"] = (LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024;
  d["salva_err"] = salvaErr;
  d["mill_stima_wh"] = lround(millStimaWh);
}

String durataTesto(unsigned long s) {
  unsigned long g = s / 86400, h = s % 86400 / 3600, m = s % 3600 / 60;
  return (g ? String(g) + " g " : String()) + String(h) + " h " + String(m) + " min";
}

String testoDiagnostica() {
  String s = "Diagnostica ESP32\nFirmware: " FW_VERSION;
  s += "\nIP: " + WiFi.localIP().toString() + ", segnale Wi-Fi " + String(WiFi.RSSI()) + " dBm";
  s += "\nAcceso da: " + durataTesto(millis() / 1000UL);
  s += "\nMemoria libera: " + String(ESP.getFreeHeap()) + " byte (minimo " + String(ESP.getMinFreeHeap()) +
       ", blocco più grande " + String(ESP.getMaxAllocHeap()) + ")";
  s += "\nUltimo riavvio: " + String(motivoReset());
  s += "\nStufa Mill: " + String(millOk() ? "ok" : "non risponde");
  s += "\nDIRIGERA: " + String(dirigeraOk() ? "ok" : "non risponde");
  s += "\n" + testoCasa();
  dgAzzeraSeNuovoGiorno();
  s += "\nDIRIGERA oggi: " + String(dgErrOggi) + " tentativi falliti, " + String(dgPerseOggi) + " letture perse (dopo 3 tentativi)";
  if (dgUltimoErr.length()) s += "\nUltimo errore DIRIGERA: " + dgUltimoErr;
  s += "\nMQTT: " + String(!mqAbilitato() ? "non configurato" : mqtt.connected() ? "collegato" : "non collegato") +
       ", riconnessioni " + String(mqRiconnessioni);
  s += "\nUltimo errore: " + (ultimoErrore.length() ? ultimoErroreTesto() + " (" + durataTesto(ultimoErroreEta()) + " fa)" : String("nessuno"));
  return s;
}

// ---------------------------------------------------------------- RESOCONTO SETTIMANALE
String settDataLunedi() {
  if (!sett.lunedi) return "";
  time_t t = (time_t)sett.lunedi * 86400 + 43200;
  struct tm tt; gmtime_r(&t, &tt);
  char b[8]; snprintf(b, sizeof(b), "%02d/%02d", tt.tm_mday, tt.tm_mon + 1);
  return String(b);
}

String testoResoconto() {
  double kwh = sett.wh / 1000.0, eur = kwh * prezzo;
  String s = "Resoconto settimana" + (sett.lunedi ? " dal " + settDataLunedi() : String()) + "\n";
  s += "Consumo: " + String(kwh, 2) + " kWh (" + String(eur, 2) + " €)";
  if (sett.precValida) {
    double d = kwh - sett.precWh / 1000.0;
    s += "\nSettimana prima: " + String(sett.precWh / 1000.0, 2) + " kWh (" + String(sett.precEur, 2) + " €), differenza " +
         (d >= 0 ? "+" : "") + String(d, 2) + " kWh";
    if (sett.precWh > 0) s += " (" + String(d >= 0 ? "+" : "") + String(d * 100000.0 / sett.precWh, 0) + "%)";
  } else {
    s += "\nSettimana prima: nessun dato";
  }
  s += "\nRiscaldamento: " + String(sett.minScalda / 60) + " h " + String(sett.minScalda % 60) + " min";
  if (sett.nT)
    s += "\nTemperatura stanza: media " + String(sett.sommaT / sett.nT, 1) + " °C, minima " + String(sett.tMin, 1) + " °C, massima " +
         String(sett.tMax, 1) + " °C";
  else
    s += "\nTemperatura stanza: nessun dato";
  return s;
}

void settimanaJson(JsonDocument &d) {
  double kwh = sett.wh / 1000.0;
  d["kwh"] = serialized(String(kwh, 3));
  d["eur"] = serialized(String(kwh * prezzo, 2));
  d["ore_scalda"] = serialized(String(sett.minScalda / 60.0, 2));
  if (sett.nT) {
    d["t_media"] = serialized(String(sett.sommaT / sett.nT, 1));
    d["t_min"] = serialized(String(sett.tMin, 1));
    d["t_max"] = serialized(String(sett.tMax, 1));
  } else {
    d["t_media"] = nullptr; d["t_min"] = nullptr; d["t_max"] = nullptr;
  }
  if (sett.precValida) {
    d["prec_kwh"] = serialized(String(sett.precWh / 1000.0, 3));
    d["prec_eur"] = serialized(String(sett.precEur, 2));
  } else {
    d["prec_kwh"] = nullptr; d["prec_eur"] = nullptr;
  }
}

// ---------------------------------------------------------------- RIAVVIO COMANDATO
unsigned long riavvioAlle = 0;       // millis() a cui riavviare, 0 = nessun riavvio
bool riavvioOfflineInviato = false;

void richiediRiavvio() { riavvioAlle = millis() + 2000UL; if (!riavvioAlle) riavvioAlle = 1; riavvioOfflineInviato = false; }

String cmdRiavvia() {
  // protezione: un comando "riavvia" rimasto nel broker non deve far riavviare di continuo
  if (millis() < 60000UL) return "ESP32 appena avviato: riavvio ignorato, riprova tra un minuto.";
  richiediRiavvio();
  return "Riavvio in corso";
}

void riavvioLoop() {
  if (!riavvioAlle) return;
  if (!riavvioOfflineInviato) {     // dopo la risposta: online = "0" come il testamento (LWT)
    riavvioOfflineInviato = true;
    if (mqtt.connected()) { mqtt.publish(mqTopic("online").c_str(), "0", true); mqtt.loop(); }
  }
  if ((long)(millis() - riavvioAlle) < 0) return;
  salvaTutto();
  if (mqtt.connected()) mqtt.disconnect();
  delay(200);
  ESP.restart();
}

// ---------------------------------------------------------------- AGGIORNAMENTO DA INTERNET (GitHub Pages)
// Solo su comando ("aggiorna"). Il controllo della versione disponibile avviene all'avvio e una volta al giorno.
const char *AGG_JSON_URL = "https://armandopastina-prog.github.io/stufa/firmware/version.json";
const char *CA_AGGIORNA = PEM_ISRG_X1 PEM_ROOT_YR PEM_DIGICERT_G2 PEM_DIGICERT_GLOBAL PEM_USERTRUST_RSA;

// true se la versione a e' piu' nuova di b. Formato "AAAA.MM.GG-rN": prima la data, poi il numero dopo "-r".
bool versionePiuNuova(const String &a, const String &b) {
  int ia = a.indexOf("-r"), ib = b.indexOf("-r");
  String da = ia >= 0 ? a.substring(0, ia) : a, db = ib >= 0 ? b.substring(0, ib) : b;
  if (da != db) return da > db;
  long ra = ia >= 0 ? a.substring(ia + 2).toInt() : 0, rb = ib >= 0 ? b.substring(ib + 2).toInt() : 0;
  return ra > rb;
}
String verDisponibile, aggUrl, aggMd5, aggStato = "ok";
size_t aggSize = 0;
bool aggDaFare = false, aggControllato = false;
unsigned long aggUltimoControllo = 0;

String httpErrore(int rc) { return "HTTP " + String(rc) + (rc < 0 ? " " + HTTPClient::errorToString(rc) : String()); }

String aggLeggiVersioneUnaVolta();
const char *AGG_MEMORIA = "memoria";   // controllo rimandato: memoria insufficiente (non e' un errore)
const unsigned long AGG_BLOCCO_MIN = 40000;   // blocco libero minimo per una connessione TLS verificata
int aggFalliti = 0;                    // controlli falliti di fila con memoria sufficiente
unsigned long aggRiprovaAlle = 0;      // se != 0: millis() del prossimo tentativo

// Legge version.json. Ritorna "" se ok, AGG_MEMORIA se rimandato, altrimenti il testo dell'errore.
// Un secondo tentativo se il primo fallisce (a volte la verifica TLS fallisce subito dopo un'altra connessione).
String aggLeggiVersione() {
  String e = aggLeggiVersioneUnaVolta();
  if (e.length() && e != AGG_MEMORIA) { Serial.printf("[AGG] primo tentativo: %s\n", e.c_str()); delay(1000); e = aggLeggiVersioneUnaVolta(); }
  return e;
}

// Aggiorna lo stato in base all'esito: "errore" solo dopo 3 fallimenti di fila con memoria sufficiente.
// Se non riuscito riprova tra 5 minuti.
void aggRegistraEsito(const String &err) {
  aggControllato = true; aggUltimoControllo = millis();
  if (err.isEmpty()) { aggFalliti = 0; aggRiprovaAlle = 0; if (aggStato != "in_corso") aggStato = "ok"; }
  else {
    aggRiprovaAlle = millis() + 5 * 60000UL; if (!aggRiprovaAlle) aggRiprovaAlle = 1;
    if (err != AGG_MEMORIA && ++aggFalliti >= 3 && aggStato != "in_corso") aggStato = "errore: controllo non riuscito, riprovo più tardi";
  }
  mqAggPubblica = true;
}

// ---------------------------------------------------------------- METEO (Open-Meteo, senza chiave)
// La posizione (comune, lat, lon) e' solo in NVS: impostata da Telegram con "posizione Nome".
bool meteoGet(const String &url, JsonDocument &d, const JsonDocument &filtro, String &err) {
  // libera memoria per il TLS: chiude Telegram e hub (si ricollegano da soli). Mai dentro un comando: solo dal ciclo principale.
  tgReset(); if (dgClientP) dgClientP->stop();
  if (ESP.getMaxAllocHeap() < AGG_BLOCCO_MIN) { err = "memoria insufficiente per la connessione sicura (" + String(ESP.getMaxAllocHeap()) + ")"; return false; }
  WiFiClientSecure c; c.setCACert(CA_AGGIORNA); c.setHandshakeTimeout(10);
  HTTPClient http; http.useHTTP10(true); http.setConnectTimeout(8000); http.setTimeout(10000);
  if (!http.begin(c, url)) { err = "indirizzo non valido"; return false; }
  int rc = http.GET();
  if (rc != 200) { err = httpErrore(rc); http.end(); return false; }
  DeserializationError e = deserializeJson(d, http.getStream(), DeserializationOption::Filter(filtro));
  http.end();
  if (e) { err = String("risposta non valida: ") + e.c_str(); return false; }
  return true;
}

String urlCodifica(const String &s) {
  String o; char b[4];
  for (unsigned char ch : s) { if (isalnum(ch) || ch == '-' || ch == '.' || ch == '_') o += (char)ch; else { snprintf(b, sizeof(b), "%%%02X", ch); o += b; } }
  return o;
}

void meteoLeggi() {
  meteoProvaMs = millis(); if (!meteoProvaMs) meteoProvaMs = 1;
  char url[330];
  snprintf(url, sizeof(url), "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m"
           "&daily=temperature_2m_mean,temperature_2m_min,temperature_2m_max&past_days=1&forecast_days=1&timezone=Europe%%2FRome", meteoLat, meteoLon);
  JsonDocument d, filtro; String err;
  filtro["current"]["temperature_2m"] = true; filtro["daily"] = true;
  if (!meteoGet(url, d, filtro, err)) { meteoErr = err; Serial.printf("[METEO] %s\n", err.c_str()); return; }
  if (d["current"]["temperature_2m"].is<float>()) meteoOra = d["current"]["temperature_2m"].as<float>();
  JsonArray tt = d["daily"]["time"];
  long oggi = giornoLocale(); if (oggi) cMeteo.avanza(oggi);
  const char *k[3] = {"temperature_2m_mean", "temperature_2m_min", "temperature_2m_max"};
  for (size_t i = 0; i < tt.size(); i++) {
    uint16_t *r = cMeteo.riga(giornoDiData(String(tt[i] | "")));
    if (!r) continue;
    for (int j = 0; j < 3; j++) { JsonVariant v = d["daily"][k[j]][i]; if (v.is<float>()) r[j] = (uint16_t)lround(v.as<float>() * 10 + 1000); }
  }
  meteoDaLeggere = false; meteoErr = ""; cPubblicaAltri = true;
}

String posRichiesta;   // comune da cercare (dal comando posizione)
String posizioneSalva(JsonDocument &d);
String cmdPosizione(const String &v) {
  if (v.isEmpty()) return meteoLuogo.length() ? "Posizione per il meteo: " + meteoLuogo + ". Per cambiarla: posizione Nome del comune"
                                              : String("Posizione non impostata. Scrivi: posizione Nome del comune");
  if (v.length() > 60) return esito(false, "Nome del comune troppo lungo.");
  posRichiesta = v;
  return "Cerco " + v + "... ti rispondo tra pochi secondi.";
}

// Ricerca del comune (dal ciclo principale): fino a 3 tentativi, poi risponde su Telegram e MQTT
void posizioneLoop() {
  if (posRichiesta.isEmpty()) return;
  String v = posRichiesta; posRichiesta = "";
  String testo;
  for (int tentativo = 1; tentativo <= 3 && testo.isEmpty(); tentativo++) {
    esp_task_wdt_reset();
    JsonDocument d, filtro; String err;
    JsonObject fr = filtro["results"].add<JsonObject>();
    fr["name"] = true; fr["latitude"] = true; fr["longitude"] = true; fr["admin1"] = true; fr["admin2"] = true;
    if (meteoGet("https://geocoding-api.open-meteo.com/v1/search?count=1&language=it&format=json&countryCode=IT&name=" + urlCodifica(v), d, filtro, err)) {
      testo = posizioneSalva(d);
    } else {
      Serial.printf("[POSIZIONE] tentativo %d: %s\n", tentativo, err.c_str());
      if (tentativo == 3) testo = esito(false, "Ricerca del comune non riuscita dopo 3 tentativi: " + err + ". Riprova tra qualche minuto.");
      else { esp_task_wdt_reset(); delay(3000); }
    }
  }
  esp_task_wdt_reset();
  tgAvvisa(testo);
  if (mqtt.connected()) mqRispondi(testo);
}

String posizioneSalva(JsonDocument &d) {
  JsonObject r = d["results"][0];
  if (r.isNull() || !r["latitude"].is<float>()) return esito(false, "Comune non trovato in Italia: controlla il nome.");
  String nome = r["name"] | "";
  nome.replace("\"", ""); nome.replace("\\", "");
  String prov = r["admin2"] | (r["admin1"] | "");
  meteoLat = r["latitude"]; meteoLon = r["longitude"]; meteoLuogo = nome.substring(0, 40);
  prefs.putFloat("metLat", meteoLat); prefs.putFloat("metLon", meteoLon); prefs.putString("metNome", meteoLuogo);
  meteoDaLeggere = true; meteoProvaMs = 0; meteoOra = NAN;
  return esito(true, "Posizione impostata: " + meteoLuogo + (prov.length() ? " (" + prov + ")" : String()) + ". La temperatura esterna arriva entro un paio di minuti.");
}

String testoMeteo() {
  if (isnan(meteoLat)) return "Temperatura esterna non disponibile: imposta il comune con  posizione Nome del comune  (es. posizione Milano).";
  long oggi = giornoLocale();
  String s = "Meteo a " + meteoLuogo + "\nOra: " + (isnan(meteoOra) ? String("--") : String(meteoOra, 1) + " °C");
  for (int d = 0; d <= 1; d++) {
    float m = meteoValore(oggi - d, 0);
    if (!isnan(m)) s += String(d ? "\nIeri" : "\nOggi") + ": media " + String(m, 1) + " °C, min " + String(meteoValore(oggi - d, 1), 1) + ", max " + String(meteoValore(oggi - d, 2), 1);
  }
  if (meteoErr.length()) s += "\nUltimo errore: " + meteoErr;
  return s;
}

// Riassunto dell'ultimo core dump (salvato in flash dal panic): task, indirizzo, causa e backtrace
String panicInfo() {
  static String cache; static bool letto = false;
  if (letto) return cache;
  letto = true;
  esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof(esp_core_dump_summary_t));
  if (!s) return cache;
  if (esp_core_dump_get_summary(s) == ESP_OK) {
    char b[24];
    cache = String("task ") + s->exc_task;
    snprintf(b, sizeof(b), " pc 0x%08x", (unsigned)s->exc_pc); cache += b;
    snprintf(b, sizeof(b), " causa %u", (unsigned)s->ex_info.exc_cause); cache += b;
    snprintf(b, sizeof(b), " vaddr 0x%08x", (unsigned)s->ex_info.exc_vaddr); cache += b;
    cache += " bt";
    for (uint32_t i = 0; i < s->exc_bt_info.depth && i < 16; i++) { snprintf(b, sizeof(b), " 0x%08x", (unsigned)s->exc_bt_info.bt[i]); cache += b; }
    if (s->exc_bt_info.corrupted) cache += " (corrotto)";
    cache += " elf ";
    for (int i = 0; i < 4; i++) { snprintf(b, sizeof(b), "%02x", s->app_elf_sha256[i]); cache += b; }
  }
  free(s);
  return cache;
}

String aggLeggiVersioneUnaVolta() {
  // libera memoria per il TLS verso GitHub: chiude Telegram e hub (si ricollegano da soli). Resta solo l'MQTT.
  tgReset(); dgClient.stop();
  if (ESP.getMaxAllocHeap() < AGG_BLOCCO_MIN) {
    Serial.printf("[AGG] rimandato: blocco libero %u\n", (unsigned)ESP.getMaxAllocHeap());
    return AGG_MEMORIA;
  }
  WiFiClientSecure c;
  c.setCACert(CA_AGGIORNA);
  c.setHandshakeTimeout(10);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(10000);
  if (!http.begin(c, AGG_JSON_URL)) return "indirizzo di version.json non valido";
  int rc = http.GET();
  if (rc != 200) {
    char tls[80] = "";
    c.lastError(tls, sizeof(tls));
    http.end();
    return "version.json " + httpErrore(rc) + (tls[0] ? String(" TLS: ") + tls : String());
  }
  JsonDocument d;
  DeserializationError e = deserializeJson(d, http.getString());
  http.end();
  if (e) return String("version.json non valido: ") + e.c_str();
  String ver = d["ver"] | "", url = d["url"] | "", md5 = d["md5"] | "";
  long size = d["size"] | 0L;
  md5.toLowerCase();
  if (ver.isEmpty() || !url.startsWith("https://") || md5.length() != 32 || size <= 0) return "version.json incompleto";
  verDisponibile = ver; aggUrl = url; aggMd5 = md5; aggSize = size;
  return "";
}

// Controllo periodico (solo lettura): avvisa una volta su Telegram se c'e' una versione nuova.
void aggControlla() {
  String err = aggLeggiVersione();
  aggRegistraEsito(err);
  Serial.printf("[AGG] controllo: %s, disponibile %s\n", err.isEmpty() ? "ok" : err.c_str(), verDisponibile.c_str());
  if (err.isEmpty() && versionePiuNuova(verDisponibile, FW_VERSION) && tgOwner.length() &&
      (prefs.isKey("aggAvv") ? prefs.getString("aggAvv", "") : String()) != verDisponibile) {
    if (tgInvia(tgOwner, "Nuova versione " + verDisponibile + " disponibile (installata " FW_VERSION "): scrivi aggiorna per installarla."))
      prefs.putString("aggAvv", verDisponibile);
  }
}

void aggControllaLoop() {
  struct tm t;
  if (millis() < 60000UL || !oraLocale(t)) return;   // serve l'ora esatta per verificare il certificato
  if (!aggControllato || (aggRiprovaAlle && (long)(millis() - aggRiprovaAlle) >= 0) ||
      (!aggRiprovaAlle && millis() - aggUltimoControllo > 24UL * 3600000UL))
    aggControlla();
}

String cmdVersione() {
  String err = aggLeggiVersione();
  aggRegistraEsito(err);
  return "Versione installata: " FW_VERSION "\nDisponibile: " +
         (err.isEmpty() ? verDisponibile + (versionePiuNuova(verDisponibile, FW_VERSION) ? " (scrivi aggiorna per installarla)"
                                            : verDisponibile == FW_VERSION ? " (già aggiornato)" : " (più vecchia: già aggiornato)")
          : err == AGG_MEMORIA ? String("controllo rimandato (memoria occupata), riprovo tra qualche minuto")
                               : "controllo non riuscito, riprovo più tardi (" + err + ")");
}

String cmdAggiorna() {
  if (millis() < 60000UL) return "ESP32 appena avviato: riprova tra un minuto.";
  if (aggDaFare || aggStato == "in_corso") return "Aggiornamento già in corso.";
  String err = aggLeggiVersione();
  aggRegistraEsito(err);
  if (err == AGG_MEMORIA) return "Memoria occupata in questo momento: riprova aggiorna tra qualche minuto.";
  if (err.length()) return "Controllo aggiornamento non riuscito, riprova più tardi (" + err + ").";
  // mai installare una versione uguale o piu' vecchia
  if (!versionePiuNuova(verDisponibile, FW_VERSION)) {
    aggStato = "ok"; mqAggPubblica = true;
    return "Già aggiornato (installata " FW_VERSION ", pubblicata " + verDisponibile + ").";
  }
  aggDaFare = true;
  aggStato = "in_corso";
  mqAggPubblica = true;
  return "Aggiornamento a " + verDisponibile + " in corso (circa un minuto).";
}

// Scarica il .bin e lo scrive nella partizione OTA libera. Ritorna "" se ok.
String aggScarica() {
  tgReset(); dgClient.stop();   // libera memoria: chiude le altre connessioni TLS tranne l'MQTT
  WiFiClientSecure c;
  c.setCACert(CA_AGGIORNA);
  c.setHandshakeTimeout(10);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(15000);
  if (!http.begin(c, aggUrl)) return "indirizzo del firmware non valido";
  int rc = http.GET();
  if (rc != 200) { http.end(); return "download " + httpErrore(rc); }
  int len = http.getSize();
  if (len > 0 && (size_t)len != aggSize) { http.end(); return "dimensione diversa da version.json (" + String(len) + " invece di " + String(aggSize) + ")"; }
  if (!Update.begin(aggSize)) { http.end(); return String("spazio non sufficiente: ") + Update.errorString(); }
  Update.setMD5(aggMd5.c_str());
  WiFiClient *s = http.getStreamPtr();
  static uint8_t buf[1024];
  size_t scritti = 0;
  unsigned long ultimo = millis();
  while (scritti < aggSize) {
    size_t disp = s->available();
    if (disp) {
      size_t n = s->readBytes(buf, min(min(disp, sizeof(buf)), aggSize - scritti));
      if (n == 0) continue;
      if (Update.write(buf, n) != n) { String e = String("scrittura: ") + Update.errorString(); Update.abort(); http.end(); return e; }
      scritti += n;
      esp_task_wdt_reset();
      ultimo = millis();
    } else {
      if (!s->connected() || millis() - ultimo > 20000UL) break;
      delay(2);
    }
    if (mqtt.connected()) mqtt.loop();
  }
  http.end();
  if (scritti != aggSize) { Update.abort(); return "download incompleto (" + String(scritti) + " di " + String(aggSize) + " byte)"; }
  if (!Update.end()) return String("verifica non riuscita: ") + Update.errorString();   // qui controlla l'MD5
  if (!Update.isFinished()) return "aggiornamento incompleto";
  return "";
}

void mqPubblicaAgg();

void aggLoop() {
  if (!aggDaFare) return;
  aggDaFare = false;
  if (mqtt.connected()) mqPubblicaAgg();
  Serial.printf("[AGG] scarico %s (%u byte)\n", verDisponibile.c_str(), (unsigned)aggSize);
  String err = aggScarica();
  String msg;
  if (err.isEmpty()) {
    aggStato = "ok";
    msg = "Aggiornamento a " + verDisponibile + " completato: riavvio.";
    richiediRiavvio();   // salva i dati (punto C) e riavvia
  } else {
    aggStato = "errore: " + err;
    msg = "Aggiornamento non riuscito: " + err + ". Resta installata la versione " FW_VERSION ".";
    segnalaErrore("Aggiornamento", err);
  }
  Serial.printf("[AGG] %s\n", msg.c_str());
  mqAggPubblica = true;
  if (mqtt.connected()) { mqRispondi(msg); mqPubblicaAgg(); }
  tgAvvisa(msg);
}

// ---------------------------------------------------------------- PUBBLICAZIONE MQTT di diag, settimana, aggiornamento
void mqPubblicaAgg() {
  mqAggPubblica = false;
  JsonDocument d;
  d["ver_installata"] = FW_VERSION;
  d["ver_disponibile"] = verDisponibile.length() ? verDisponibile.c_str() : nullptr;
  d["stato"] = aggStato;
  String s; serializeJson(d, s);
  mqtt.publish(mqTopic("aggiornamento").c_str(), s.c_str(), true);
}

// ---------------------------------------------------------------- MISURATORE DELLA CASA (Tuya locale 3.5) E LIMITE DI POTENZA
// Connessione TCP locale (porta 6668, niente TLS) tenuta aperta. Protocollo 3.5: pacchetti 0x6699, AES-128-GCM.
// Negoziazione della chiave di sessione (comandi 3/4/5), poi ogni 10 s heartbeat (9) e richiesta del punto dati 6
// (phase_a: tensione, corrente, potenza). Il misuratore risponde con aggiornamenti (comando 8).
WiFiClient tyC;
int tyFase = 0;                  // 0 scollegato, 1 negoziazione, 2 sessione aperta
uint8_t tySess[16], tyNonce[16];
uint32_t tySeq = 1;
uint8_t tyBuf[640]; size_t tyLen = 0;   // il pacchetto piu' grande (stato completo) e' ~450 byte
unsigned long tyUltimoTentativo = 0, tyUltimoInvio = 0, tyUltimoDato = 0, tyFaseDa = 0;
int casaW = -1;                  // potenza della casa (W), -1 = mai letta
unsigned long casaMs = 0;        // millis() dell'ultima lettura
float casaV = NAN, casaA = NAN;
int faseW = -1; unsigned long faseMs = 0;                 // potenza istantanea (phase_a), arriva solo a volte
long eUltimo = -1; unsigned long eScattoMs = 0, eIntervallo = 0, eWMs = 0; int eW = -1;   // stima dal contatore
String tyStato = "non configurato";
// limite
int limSopra = 0;                // letture consecutive sopra soglia
unsigned long limDa = 0, limSottoDa = 0;   // inizio pausa / inizio del periodo sotto il rientro
String limDaOra;                 // ora di inizio pausa (testo)
int stufaWRif = 0;               // potenza della stufa usata per stimare il rientro
bool tyAvvisatoGiu = false;
bool casaDaPubblicare = false; int casaWPubblicata = -10000; unsigned long casaPubblicataMs = 0;

bool casaValida() { return casaW >= 0 && casaMs && millis() - casaMs < 120000UL; }

void tyHmac(const uint8_t *k, const uint8_t *d, size_t n, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), k, 16, d, n, out);
}

// Invia un pacchetto 3.5 cifrato con la chiave k
bool tyInvia(const uint8_t *k, uint32_t cmd, const uint8_t *dati, size_t n) {
  if (n > 400) return false;
  uint8_t p[18 + 12 + 400 + 16 + 4];
  uint32_t len = n + 28;
  uint8_t h[18] = {0, 0, 0x66, 0x99, 0, 0,
                   (uint8_t)(tySeq >> 24), (uint8_t)(tySeq >> 16), (uint8_t)(tySeq >> 8), (uint8_t)tySeq,
                   (uint8_t)(cmd >> 24), (uint8_t)(cmd >> 16), (uint8_t)(cmd >> 8), (uint8_t)cmd,
                   (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len};
  tySeq++;
  memcpy(p, h, 18);
  uint8_t *iv = p + 18;
  esp_fill_random(iv, 12);
  mbedtls_gcm_context g; mbedtls_gcm_init(&g);
  bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, k, 128) == 0 &&
            mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, iv, 12, h + 4, 14, dati, p + 30, 16, p + 30 + n) == 0;
  mbedtls_gcm_free(&g);
  if (!ok) return false;
  uint8_t *s = p + 30 + n + 16; s[0] = 0; s[1] = 0; s[2] = 0x99; s[3] = 0x66;
  return tyC.write(p, 30 + n + 16 + 4) == 30 + n + 16 + 4;
}

void tyChiudi(const char *motivo) {
  if (tyFase || tyC.connected()) Serial.printf("[TUYA] chiuso: %s\n", motivo);
  tyC.stop(); tyFase = 0; tyLen = 0;
  tyStato = motivo;
}

// Interpreta il testo JSON di un pacchetto: cerca il punto dati 6 (phase_a)
void tyDati(const char *js, size_t n) {
  JsonDocument d;
  if (deserializeJson(d, js, n)) return;
  JsonObject dps = d["dps"].is<JsonObject>() ? d["dps"].as<JsonObject>() : d["data"]["dps"].as<JsonObject>();
  if (dps.isNull()) return;
  tyUltimoDato = millis();
  // contatore di energia (punto dati 1, centesimi di kWh = 10 Wh): il misuratore lo manda a ogni scatto,
  // quindi il tempo tra due scatti da' la potenza media: W = 10 Wh * 3600 s / intervallo
  if (dps["1"].is<long>()) {
    long e = dps["1"].as<long>();
    casaContatore(e);
    if (eUltimo >= 0 && e > eUltimo && e - eUltimo < 50) {
      if (eScattoMs) {
        unsigned long dt = millis() - eScattoMs;
        if (dt > 500) { eW = (int)((e - eUltimo) * 36000000UL / dt); eIntervallo = dt / (e - eUltimo); eWMs = millis(); }
      }
      eScattoMs = millis();
    }
    eUltimo = e;
  }
  const char *fa = dps["6"] | (const char *)nullptr;
  if (!fa) return;
  uint8_t b[16]; size_t bl = 0;
  if (mbedtls_base64_decode(b, sizeof(b), &bl, (const uint8_t *)fa, strlen(fa)) || bl < 8) return;
  casaV = ((b[0] << 8) | b[1]) / 10.0f;
  casaA = ((b[2] << 16) | (b[3] << 8) | b[4]) / 1000.0f;
  faseW = (b[5] << 16) | (b[6] << 8) | b[7];
  faseMs = millis();
}

// Potenza della casa: il valore istantaneo (phase_a) se recente, altrimenti la stima dal contatore.
// Senza nuovi scatti la stima scende (se non scatta da T secondi la potenza e' al massimo 36000/T W).
void casaAggiorna() {
  if (tyFase != 2) return;   // sessione chiusa: casaMs invecchia e la funzione si sospende dopo 2 minuti
  int w = -1; const char *fonte = "";
  if (faseMs && millis() - faseMs < 25000UL) { w = faseW; fonte = "ok (istantanea)"; }
  else if (eWMs && eScattoMs) {
    unsigned long t = millis() - eScattoMs;
    w = eW;
    if (t > eIntervallo && t > 0) { int max = (int)(36000000UL / t); if (max < w) w = max; }
    fonte = "ok (dal contatore)";
  } else if (eUltimo >= 0 && millis() - tyFaseDa > 60000UL) {
    // nessuno scatto da oltre un minuto dall'apertura: consumo basso (< 600 W)
    unsigned long t = millis() - (eScattoMs ? eScattoMs : tyFaseDa);
    w = (int)(36000000UL / t); fonte = "ok (dal contatore)";
  }
  if (w < 0) return;
  casaW = w; casaMs = millis(); tyStato = fonte;
  if (abs(casaW - casaWPubblicata) > 100) casaDaPubblicare = true;
}

void tyRicevi() {
  while (tyC.available() && tyLen < sizeof(tyBuf)) tyBuf[tyLen++] = tyC.read();
  while (tyLen >= 22) {
    if (!(tyBuf[0] == 0 && tyBuf[1] == 0 && tyBuf[2] == 0x66 && tyBuf[3] == 0x99)) { tyChiudi("dati non validi"); return; }
    uint32_t cmd = ((uint32_t)tyBuf[10] << 24) | ((uint32_t)tyBuf[11] << 16) | (tyBuf[12] << 8) | tyBuf[13];
    uint32_t len = ((uint32_t)tyBuf[14] << 24) | ((uint32_t)tyBuf[15] << 16) | (tyBuf[16] << 8) | tyBuf[17];
    if (len < 28 || len > sizeof(tyBuf) - 22) { tyChiudi("pacchetto troppo grande"); return; }
    if (tyLen < 22 + len) return;   // pacchetto incompleto: aspetta il resto
    size_t n = len - 28;
    static uint8_t pt[640];
    const uint8_t *k = tyFase == 2 ? tySess : (const uint8_t *)tyKey.c_str();
    mbedtls_gcm_context g; mbedtls_gcm_init(&g);
    bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, k, 128) == 0 &&
              mbedtls_gcm_auth_decrypt(&g, n, tyBuf + 18, 12, tyBuf + 4, 14, tyBuf + 18 + 12 + n, 16, tyBuf + 30, pt) == 0;
    mbedtls_gcm_free(&g);
    size_t usato = 22 + len;
    memmove(tyBuf, tyBuf + usato, tyLen - usato); tyLen -= usato;
    if (!ok) { tyChiudi("chiave non valida"); return; }
    if (tyFase == 2) tyUltimoDato = millis();   // anche la risposta all'heartbeat dice che il misuratore c'e'
    if (tyFase == 1 && cmd == 4) {
      const uint8_t *p = n >= 52 ? pt + 4 : pt;   // codice di ritorno davanti
      uint8_t atteso[32]; tyHmac((const uint8_t *)tyKey.c_str(), tyNonce, 16, atteso);
      if (memcmp(atteso, p + 16, 32)) { tyChiudi("negoziazione non valida"); return; }
      uint8_t risp[32]; tyHmac((const uint8_t *)tyKey.c_str(), p, 16, risp);
      tyInvia((const uint8_t *)tyKey.c_str(), 5, risp, 32);
      // chiave di sessione = AES-GCM(chiave locale, iv = nonce[0..12]) di (nonce XOR nonce remoto), primi 16 byte
      uint8_t x[16], tag[16];
      for (int i = 0; i < 16; i++) x[i] = tyNonce[i] ^ p[i];
      mbedtls_gcm_init(&g);
      mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, (const uint8_t *)tyKey.c_str(), 128);
      mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, 16, tyNonce, 12, nullptr, 0, x, tySess, 16, tag);
      mbedtls_gcm_free(&g);
      tyFase = 2; tyFaseDa = millis(); tyUltimoDato = millis();
      tyInvia(tySess, 0x10, (const uint8_t *)"{}", 2);   // stato completo
      tyUltimoInvio = 0;                                  // chiede subito la potenza
      Serial.println("[TUYA] sessione aperta");
    } else if (tyFase == 2) {
      size_t i = 0;
      while (i < n && pt[i] != '{') i++;
      if (i < n) tyDati((const char *)pt + i, n - i);
    }
  }
}

void tyLoop() {
  if (tyId.isEmpty() || tyKey.length() != 16 || tyIp.isEmpty()) { tyStato = "non configurato"; return; }
  if (tyFase == 0) {
    // assente da oltre 2 minuti: un tentativo al minuto (ogni tentativo blocca fino a 2 s)
    unsigned long attesa = casaValida() || (!casaMs && millis() < 120000UL) ? 15000UL : 60000UL;
    if (tyUltimoTentativo && millis() - tyUltimoTentativo < attesa) return;
    tyUltimoTentativo = millis();
    if (!tyC.connect(tyIp.c_str(), 6668, 2000)) { tyStato = "non raggiungibile"; return; }
    tyC.setNoDelay(true);
    esp_fill_random(tyNonce, 16);
    tySeq = 1; tyLen = 0;
    eUltimo = -1; eScattoMs = 0; eWMs = 0;   // dopo la riconnessione l'intervallo tra scatti riparte da zero
    if (!tyInvia((const uint8_t *)tyKey.c_str(), 3, tyNonce, 16)) { tyChiudi("invio non riuscito"); return; }
    tyFase = 1; tyFaseDa = millis();
    return;
  }
  if (!tyC.connected()) { tyChiudi("connessione chiusa"); return; }
  tyRicevi();
  if (tyFase == 1 && millis() - tyFaseDa > 5000UL) { tyChiudi("nessuna risposta alla negoziazione"); return; }
  if (tyFase == 2) {
    if (millis() - tyUltimoDato > 45000UL) { tyChiudi("nessun dato da 45 s"); return; }
    if (!tyUltimoInvio || millis() - tyUltimoInvio >= 10000UL) {
      tyUltimoInvio = millis();
      tyInvia(tySess, 9, (const uint8_t *)"{}", 2);                       // heartbeat
      tyInvia(tySess, 0x12, (const uint8_t *)"{\"dpId\":[6]}", 12);       // aggiorna la potenza
    }
  }
}

// Logica del limite: chiamata a ogni nuova lettura e ogni secondo
void limiteLoop() {
  static unsigned long ultimo = 0, sopraDa = 0;
  if (millis() - ultimo < 1000UL) return;
  ultimo = millis();
  casaAggiorna();
  // potenza della stufa a piena potenza (W): misurata dalla Mill quando non e' ridotta
  if (potenzaMill > 100 && millPotPct >= 20) stufaWRif = (int)(potenzaMill * potNormale / millPotPct);
  int stufaW = stufaWRif > 0 ? stufaWRif : 1350;
  int stufaRid = stufaW * LIM_RIDOTTA / max(potNormale, 10);   // potenza a potenza ridotta
  bool vaNormale = !casaValida() || !limiteOn;
  // misuratore assente da 2 minuti: funzione sospesa, la stufa continua normalmente (avviso una volta)
  // anche se non ha mai risposto dall'avvio (dopo 5 minuti)
  bool tyConfigurato = tyId.length() && tyKey.length() == 16 && tyIp.length();
  if (!casaValida() && (casaMs || (tyConfigurato && millis() > 300000UL)) && !tyAvvisatoGiu && limiteOn) {
    tyAvvisatoGiu = true;
    tgAvvisa("Attenzione: il misuratore della casa non risponde. Il limite dei consumi è sospeso finché non torna.");
  }
  if (casaValida() && tyAvvisatoGiu) { tyAvvisatoGiu = false; if (limiteOn) tgAvvisa("Misuratore di potenza di nuovo raggiungibile: limite attivo."); }
  if (vaNormale) {
    if (inPausaLimite || limRidottaOn) limiteLivello(0);
    sopraDa = 0; limSottoDa = 0;
    return;
  }
  bool sopra = casaW > sogliaW;
  if (sopra) { if (!sopraDa) sopraDa = millis(); } else sopraDa = 0;
  if (!limRidottaOn && !inPausaLimite) {
    // 1) casa sopra la soglia per 10 s: potenza della stufa ridotta
    if (sopraDa && millis() - sopraDa >= 10000UL) {
      if (limiteLivello(1)) {
        sopraDa = 0;
        if (!stufaSpenta && attivo)
          tgAvvisa("Casa a " + String(casaW) + " W (limite " + String(sogliaW) + " W): stufa ridotta al " + String(LIM_RIDOTTA) + " %.");
      }
    }
    return;
  }
  if (limRidottaOn && !inPausaLimite) {
    // 2) ancora sopra la soglia per 60 s con la potenza ridotta: pausa completa
    if (sopraDa && millis() - sopraDa >= 60000UL && millis() - limDa >= 60000UL) {
      limiteLivello(2); sopraDa = 0;
      if (!stufaSpenta && attivo) tgAvvisa("Casa ancora a " + String(casaW) + " W anche con la stufa ridotta: stufa in pausa.");
      return;
    }
    // rientro alla potenza normale: casa + la potenza che la stufa aggiungerebbe sotto il rientro per 2 minuti
    int extra = potenzaUtile > 100 ? max(stufaW - (int)potenzaMill, 0) : stufaW;
    if (!sopra && casaW + extra < rientroW) { if (!limSottoDa) limSottoDa = millis(); } else limSottoDa = 0;
    if (limSottoDa && millis() - limSottoDa >= 120000UL) {
      limiteLivello(0);
      if (!stufaSpenta && attivo) tgAvvisa("Consumi rientrati (casa " + String(casaW) + " W): stufa di nuovo a piena potenza.");
    }
    return;
  }
  // 3) in pausa: rientro (a potenza ridotta) quando casa + stufa ridotta resta sotto il rientro per 2 minuti,
  //    dopo almeno 3 minuti di pausa. Se la stufa sta gia' assorbendo (antigelo) e' gia' nella misura della casa.
  int stima = casaW + (potenzaUtile > 100 ? 0 : stufaRid);
  if (stima < rientroW) { if (!limSottoDa) limSottoDa = millis(); } else limSottoDa = 0;
  if (limSottoDa && millis() - limSottoDa >= 120000UL && millis() - limDa >= 180000UL) {
    limiteLivello(1);
    if (!stufaSpenta && attivo) tgAvvisa("Consumi in calo (casa " + String(casaW) + " W): stufa ripartita a potenza ridotta.");
  }
}

// Cambia livello del limite: 0 normale, 1 potenza ridotta, 2 pausa
bool limiteLivello(int liv) {
  bool rid = liv >= 1;
  if (rid != limRidottaOn) {
    // la riduzione si applica alla Mill; se non riesce si riprova dopo 30 s
    limRidottaOn = rid;
    if (!millApplicaPotenza()) { limRidottaOn = !rid; return false; }
  }
  bool primaPausa = inPausaLimite;
  inPausaLimite = liv == 2;
  if (liv > 0 && (liv == 1 && !primaPausa)) { limDa = millis(); limDaOra = oraAdesso(); }
  if (liv == 2) { limDa = millis(); limDaOra = oraAdesso(); }
  limSottoDa = 0;
  ultimoPoll = 0; aggiornaAnticipo(); mqStatoCambiato = true;
  Serial.printf("[LIMITE] livello %d (casa %d W)\n", liv, casaW);
  return true;
}
bool limRidotta() { return limRidottaOn; }

String limiteJson() {
  JsonDocument d;
  d["attivo"] = limiteOn ? 1 : 0;
  d["soglia_w"] = sogliaW;
  d["rientro_w"] = rientroW;
  d["in_pausa"] = pausaLimiteAttiva() ? 1 : 0;
  d["stato"] = pausaLimiteAttiva() ? "pausa" : limRidottaOn ? "ridotta" : "normale";
  d["potenza_pct"] = millPotPct;
  d["potenza_normale_pct"] = potNormale;
  d["da"] = (pausaLimiteAttiva() || limRidottaOn) ? limDaOra : String();
  d["misuratore"] = tyStato;
  String s; serializeJson(d, s); return s;
}

// Pubblica casa_w ogni 30 s o se cambia di oltre 100 W
void casaPubblicaSeServe() {
  if (!mqtt.connected() || !casaValida()) return;
  if (!casaDaPubblicare && millis() - casaPubblicataMs < 30000UL) return;
  casaDaPubblicare = false; casaPubblicataMs = millis(); casaWPubblicata = casaW;
  mqtt.publish(mqTopic("casa_w").c_str(), String(casaW).c_str(), true);
}

String cmdLimiteOn(String v) {
  v.trim(); v.toLowerCase();
  if (v != "on" && v != "off") return esito(false, "Valore non valido: usa on o off.");
  limiteOn = v == "on"; prefs.putBool("limOn", limiteOn); mqStatoCambiato = true; ultimoPoll = 0;
  return esito(true, limiteOn ? "Limite di potenza attivo: pausa sopra " + String(sogliaW) + " W, rientro sotto " + String(rientroW) + " W."
                              : String("Limite di potenza disattivato."));
}
String cmdSoglia(const String &v, bool rientro) {
  float x;
  if (!leggiNumero(v, x) || x < 500 || x > 15000) return esito(false, "Valore non valido: usa un numero di watt tra 500 e 15000.");
  int w = lroundf(x);
  if (rientro && w >= sogliaW) return esito(false, "Il rientro deve essere più basso della soglia (" + String(sogliaW) + " W).");
  if (!rientro && w <= rientroW) return esito(false, "La soglia deve essere più alta del rientro (" + String(rientroW) + " W).");
  if (rientro) { rientroW = w; prefs.putInt("limRie", w); } else { sogliaW = w; prefs.putInt("limSog", w); }
  mqStatoCambiato = true;
  return esito(true, String(rientro ? "Rientro" : "Soglia") + " impostato a " + String(w) + " W.");
}

// Potenza vera della stufa (W): quella letta dalla Mill, 0 se non sta scaldando
int stufaWOra() {
  if (!millOk() || segnaleMill == 0 || (!millAccesa && segnaleMill < 0)) return 0;
  return lroundf(potenzaMill);
}

String cmdPid(String v) {
  v.trim(); v.toLowerCase();
  if (v.isEmpty()) return "PID " + String(pidOn ? "attivo" : "spento") + ": " + pidJson();
  if (v != "on" && v != "off") return esito(false, "Valore non valido: usa on o off.");
  pidOn = v == "on"; prefs.putBool("pidOn", pidOn);
  pidPct = -1; pidUsato = false; ultimoPoll = 0; mqStatoCambiato = true;
  return esito(true, pidOn ? String("PID attivo: la potenza della stufa viene dosata sul termometro della stanza.") : String("PID spento: torna il vecchio acceso/spento."));
}

String cmdPotenzaMax(const String &v) {
  float x;
  if (!leggiNumero(v, x) || x < 20 || x > 100) return esito(false, "Valore non valido: usa una percentuale tra 20 e 100.");
  potNormale = lroundf(x); prefs.putInt("potNorm", potNormale);
  if (!millApplicaPotenza()) return esito(false, "Salvato, ma la stufa Mill non risponde: lo applico appena possibile.");
  mqStatoCambiato = true;
  return esito(true, "Potenza massima della stufa: " + String(potNormale) + " %.");
}

String testoCasa() {
  if (tyId.isEmpty()) return "Misuratore casa: non configurato";
  String s = "Casa: " + (casaValida() ? String(casaW) + " W" : "-- (" + tyStato + ")");
  s += "\nLimite: " + (limiteOn ? String("attivo, pausa sopra ") + sogliaW + " W, rientro sotto " + rientroW + " W" : String("spento"));
  if (pausaLimiteAttiva()) s += "\nSTUFA IN PAUSA PER POTENZA dalle " + limDaOra;
  else if (limRidottaOn) s += "\nStufa ridotta al " + String(LIM_RIDOTTA) + " % per potenza dalle " + limDaOra;
  s += "\nStufa: " + String(stufaWOra()) + " W, potenza massima " + String(millPotPct >= 0 ? millPotPct : potNormale) + " %";
  s += pidOn ? (pidUsato ? "\nRegolazione: PID, potenza " + String(pidPct) + " %" : String("\nRegolazione: PID (in attesa)")) : String("\nRegolazione: acceso/spento");
  if (tempRiserva) s += "\nTermometro di riserva: temperatura della Mill " + String(millTemp, 1) + " °C";
  return s;
}

void mqDiagSeServe() {
  if (mqAggPubblica) mqPubblicaAgg();
  if (mqDiagUltima && millis() - mqDiagUltima < 60000UL) return;
  mqDiagUltima = millis();
  if (!mqDiagUltima) mqDiagUltima = 1;
  String s;
  { JsonDocument d; diagJson(d); serializeJson(d, s); }
  mqtt.publish(mqTopic("diag").c_str(), s.c_str(), true);
  s = "";
  { JsonDocument d; settimanaJson(d); serializeJson(d, s); }
  mqtt.publish(mqTopic("settimana").c_str(), s.c_str(), true);
}

// Grafico SVG delle ultime 24 ore per la pagina web
void svgStoria(String &h, const std::function<void(bool)> &svuota) {
  int lo = INT16_MAX, hi = INT16_MIN;
  for (int k = 0; k < stConta; k++) {
    int16_t a = stTemp[stIdx(k)], b = stObj[stIdx(k)];
    if (a != ST_NULLO) { lo = min(lo, (int)a); hi = max(hi, (int)a); }
    if (b != ST_NULLO) { lo = min(lo, (int)b); hi = max(hi, (int)b); }
  }
  if (lo > hi) { h += "<small>Nessun dato ancora: il primo punto arriva entro 10 minuti.</small>"; return; }
  lo -= 5; hi += 5;
  if (hi - lo < 20) { int c = (hi + lo) / 2; lo = c - 10; hi = c + 10; }
  auto px = [](int k, int conta) { return (ST_N - conta + k) * 476 / (ST_N - 1) + 2; };
  auto py = [lo, hi](int v) { return 8 + (hi - v) * 104 / (hi - lo); };
  h += "<svg viewBox='0 0 480 150' style='width:100%;height:auto;display:block'>"
       "<rect x='0' y='120' width='480' height='28' fill='#f6f1e4'/>";
  // barre: frazione del periodo in cui la stufa scaldava
  h += "<path fill='#eaa53c' d='";
  for (int k = 0; k < stConta; k++) {
    uint8_t s = stSc[stIdx(k)];
    if (s == 255 || s == 0) continue;
    int alt = max(1, s * 28 / 100);
    h += "M" + String(px(k, stConta) - 1) + " 148v-" + alt + "h3v" + alt + "z";
    svuota(false);
  }
  h += "'/>";
  for (int serie = 0; serie < 2; serie++) {
    h += serie ? "<path fill='none' stroke='#a69a64' stroke-width='1.5' stroke-dasharray='4 3' d='"
               : "<path fill='none' stroke='#22201b' stroke-width='2' stroke-linejoin='round' d='";
    bool penna = false;
    for (int k = 0; k < stConta; k++) {
      int16_t v = serie ? stObj[stIdx(k)] : stTemp[stIdx(k)];
      if (v == ST_NULLO) { penna = false; continue; }
      h += (penna ? "L" : "M") + String(px(k, stConta)) + " " + String(py(v)) + " ";
      penna = true;
      svuota(false);
    }
    h += "'/>";
  }
  h += "<g font-size='11' fill='#7a7465'><text x='4' y='17'>" + String(hi / 10.0, 1) + "&deg;</text>"
       "<text x='4' y='110'>" + String(lo / 10.0, 1) + "&deg;</text>"
       "<text x='4' y='138'>24 h fa</text><text x='476' y='138' text-anchor='end'>ora</text></g></svg>"
       "<small>&#9473; stanza &nbsp; &#9476; obiettivo &nbsp; <span style='color:#eaa53c'>&#9646;</span> stufa accesa</small>";
  svuota(true);
}

const char PAGINA_TESTA[] PROGMEM =
  "<!doctype html><html><head><meta charset='utf-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<meta http-equiv='refresh' content='30'><title>Stufa camera</title><style>"
  "*{box-sizing:border-box}"
  "body{margin:0;background:#fbf8f1;color:#22201b;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Helvetica,Arial,sans-serif}"
  ".w{max-width:520px;margin:0 auto;padding:16px 14px 32px}"
  ".c{background:#fffdf8;border:1px solid #ece6d8;border-radius:20px;padding:16px 14px;margin:0 0 14px}"
  "h3{margin:0 0 10px;font-size:17px}"
  ".top{background:#c9d3cc;border-radius:22px;padding:20px 22px;margin:0 0 14px}"
  ".top .n{font-size:17px;font-weight:600}"
  ".top .t{font-size:64px;font-weight:300;line-height:1.1;margin:6px 0 2px}"
  ".top .u{color:#3d4a42;margin:0 0 12px}"
  ".pl{display:inline-block;border-radius:999px;padding:6px 14px;font-size:15px;font-weight:600;background:#fffdf8;color:#5b574d}"
  ".pl.scalda{background:#fcebd2;color:#b06d0e}"
  ".pl.sicura{background:#f6dcd6;color:#9c3a2a}"
  ".sub{font-size:14px;color:#5b574d;margin-top:10px}"
  ".modi{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:10px;margin:0 0 10px}"
  ".m{border-radius:18px;padding:12px 4px 14px;text-align:center;border:2px solid transparent}"
  ".m .l{font-weight:600;font-size:15px}"
  ".m input{width:100%;min-width:0;border:0;background:transparent;text-align:center;font-size:28px;font-weight:300;color:#22201b;padding:4px 0;margin:4px 0 0;-moz-appearance:textfield;appearance:textfield}"
  ".m input::-webkit-inner-spin-button,.m input::-webkit-outer-spin-button{-webkit-appearance:none;margin:0}"
  ".m .g{font-size:12px;font-weight:600;height:16px;text-transform:uppercase;letter-spacing:.04em}"
  ".C{background:#fcebd2}.C .l,.C .g{color:#b8790f}.C.on{border-color:#eaa53c}"
  ".S{background:#e9dbe3}.S .l,.S .g{color:#83536f}.S.on{border-color:#a9789b}"
  ".A{background:#e5eedb}.A .l,.A .g{color:#4f7d33}.A.on{border-color:#7fb25d}"
  "button{background:#a69a64;color:#fff;border:0;border-radius:999px;padding:10px 20px;font-size:16px;font-weight:600;cursor:pointer}"
  "button.sec{background:#fffdf8;color:#6f6640;border:1px solid #d9d1bc}"
  "select,.gr input{font-size:16px;padding:9px 12px;border:1px solid #ece6d8;border-radius:12px;background:#fbf8f1;color:#22201b}"
  ".r{display:flex;gap:10px;align-items:center;flex-wrap:wrap}.r select{flex:1;min-width:0}"
  ".gr{display:grid;grid-template-columns:38px minmax(0,1fr);gap:8px 10px;align-items:center;margin:0 0 12px}"
  ".gr input{width:100%;min-width:0;font-family:ui-monospace,Menlo,Consolas,monospace;font-size:13px;padding:9px 8px}"
  ".gr span{font-weight:600}"
  "small{color:#7a7465}"
  ".imp{background:transparent;border:1px dashed #ddd5c2;border-radius:20px;padding:14px 16px;font-size:14px;color:#5b574d}"
  ".imp h3{color:#7a7465;font-size:14px;text-transform:uppercase;letter-spacing:.06em}"
  ".imp p{margin:8px 0}.imp form{margin:8px 0}.imp select{font-size:14px}.imp button{font-size:14px;padding:8px 16px}"
  ".err{color:#9c3a2a;background:#f6dcd6;border-radius:12px;padding:10px 12px}"
  ".kv{display:grid;grid-template-columns:minmax(0,1fr) auto;gap:6px 10px;font-size:15px}.kv b{font-weight:600;text-align:right}"
  ".c input[type=date]{flex:1;min-width:0;font-size:16px;padding:9px 12px;border:1px solid #ece6d8;border-radius:12px;background:#fbf8f1;color:#22201b}"
  ".op{display:grid;grid-template-columns:minmax(0,1fr) 96px;gap:6px 10px;align-items:center;margin:8px 0}"
  ".op input[type=number]{width:100%;font-size:14px;padding:7px 8px;border:1px solid #ece6d8;border-radius:10px;background:#fbf8f1;color:#22201b}"
  "</style></head><body><div class='w'>";

void paginaHome() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html", "");
  server.sendContent_P(PAGINA_TESTA);
  String h;
  h.reserve(2200);
  auto svuota = [&h](bool sempre) { if (sempre || h.length() > 1500) { server.sendContent(h); h = ""; } };

  if (token.isEmpty()) {
    h += "<div class='top'><div class='n'>Stanza da letto</div>"
         "<p>L'ESP32 non &egrave; ancora collegato all'hub DIRIGERA.</p>"
         "<form method='post' action='/abbina'><button>Collega DIRIGERA</button></form>"
         "<p class='sub'>Dopo aver premuto, hai 60 secondi per premere il pulsante sul retro dell'hub.</p></div>";
  } else {
    char modo = modoAttuale();
    // riquadro in alto: temperatura e stato della stufa
    const char *cls = stato == RISCALDA ? "scalda" : (stato == SICURA || stato == FINESTRA) ? "sicura" : "";
    const char *testoPill = stato == RISCALDA ? "Sta scaldando" : stato == RIPOSO ? "In pausa" : stato == SICURA ? "Modalit&agrave; sicura"
                          : stato == MANUALE ? "Controllo automatico spento" : stato == FINESTRA ? "Finestra aperta" : "In avvio";
    h += "<div class='top'><div class='n'>Stanza da letto</div><div class='t'>" +
         (isnan(tempStanza) ? String("--") : String(tempStanza, 1)) + "&deg;</div><div class='u'>";
    h += isnan(umidita) ? String("&nbsp;") : "Umidit&agrave; " + String(umidita, 0) + "%";
    if (stufaSpenta) { cls = "sicura"; testoPill = "Stufa spenta"; }
    else if (pausaLimiteAttiva() && attivo) { cls = "sicura"; testoPill = "Pausa per potenza"; }
    h += String("</div><span class='pl ") + cls + "'>" + testoPill + "</span>";
    struct tm ora;
    String pc = prossimoCambio();
    h += "<div class='sub'>" + (oraLocale(ora) ? String(GIORNI[(ora.tm_wday + 6) % 7]) + " " + hhmm(ora.tm_hour * 60 + ora.tm_min)
                                                : String("Ora non ancora sincronizzata")) +
         " &middot; " + nomeModo(modo) + " " + String(tempModo(modo), 1) + "&deg;" +
         (sostituisci ? " (sostituita)" : "") + (pc.length() ? "<br>Prossimo cambio: " + pc : String());
    if (stufaSpenta)
      h += "<br><b>Stufa spenta</b>: solo antigelo " + String(antigelo, 1) + "&deg;"
           "<form method='post' action='/sost' style='margin-top:8px'><button name='m' value=''>Accendi</button></form>";
    if (!tyId.isEmpty())
      h += "<br>Casa: <b>" + (casaValida() ? String(casaW) + " W" : String("--")) + "</b> &middot; limite " +
           (limiteOn ? String(sogliaW) + "/" + String(rientroW) + " W" : String("spento")) +
           (pausaLimiteAttiva() ? " &middot; <b>stufa in pausa per potenza</b> dalle " + limDaOra : String());
    if (anticipoInCorso)
      h += "<br><b>Avvio anticipato</b>: gi&agrave; a " + String(tempModo(anticipoModo), 1) + "&deg; per " + nomeModo(anticipoModo) +
           " delle " + hhmm(anticipoOra);
    if (finestraAttiva) {
      long resto = ((long)FINESTRA_MS - (long)(millis() - finestraInizio)) / 1000;
      h += "<br><b>Finestra aperta</b>: pausa fino alle " + oraTra(resto > 0 ? resto : 0);
    }
    h += "</div></div>";
    svuota(true);

    // grafico ultime 24 ore
    h += "<div class='c'><h3>Ultime 24 ore</h3>";
    svgStoria(h, svuota);
    h += "</div>";

    // consumi
    h += "<div class='c'><h3>Consumi (stima)</h3><div class='kv'>"
         "<span>Oggi</span><b>" + String(whOggi / 1000.0, 2) + " kWh &middot; " + String(whOggi / 1000.0 * prezzo, 2) + " &euro;</b>"
         "<span>Ieri</span><b>" + String(whIeri / 1000.0, 2) + " kWh &middot; " + String(whIeri / 1000.0 * prezzo, 2) + " &euro;</b>"
         "<span>Potenza ora</span><b>" + String(potenzaUtile, 0) + " W</b>"
         "<span>Velocit&agrave; di riscaldamento</span><b>" + String(velocita, 1) + " &deg;C/h</b></div></div>";
    svuota(false);

    // tre schede delle modalita', con le temperature modificabili
    h += "<form method='post' action='/temp' class='c'><h3>Temperature</h3><div class='modi'>";
    const char lettere[3] = {'C', 'S', 'A'};
    const char *campi[3] = {"c", "s", "a"};
    for (int i = 0; i < 3; i++) {
      char l = lettere[i];
      h += String("<label class='m ") + l + (modo == l ? " on" : "") + "'><div class='l'>" + nomeModo(l) + "</div>"
           "<input name='" + campi[i] + "' type='number' inputmode='decimal' step='0.5' min='5' max='28' value='" + String(tempModo(l), 1) +
           "'><div class='g'>" + (modo == l ? "Corrente" : "") + "</div></label>";
    }
    h += "</div><button>Salva</button></form>";
    svuota(false);

    // sostituisci
    h += "<form method='post' action='/sost' class='c'><h3>Sostituisci fino al prossimo cambio</h3><div class='r'><select name='m'>";
    h += String("<option value=''") + (sostituisci || stufaSpenta ? "" : " selected") + ">Segui il programma</option>";
    for (char l : lettere)
      h += String("<option value='") + l + "'" + (sostituisci == l && !stufaSpenta ? " selected" : "") + ">" + nomeModo(l) + "</option>";
    h += String("<option value='X'") + (stufaSpenta ? " selected" : "") + ">Spenta (finch&eacute; non la riaccendi)</option>";
    h += "</select><button>Applica</button></div></form>";
    svuota(false);

    // programma settimanale
    h += "<form method='post' action='/prog' class='c'><h3>Programma settimanale</h3>"
         "<small>Ora di inizio + lettera: C = Comfort, S = Sonno, A = Assente</small><div class='gr' style='margin-top:10px'>";
    for (int g = 0; g < 7; g++) {
      h += String("<span>") + GIORNI[g] + "</span><input name='d" + g + "' value='" + prog[g] + "'>";
      svuota(false);
    }
    h += "</div><button>Salva programma</button></form>";
    svuota(true);

    // impostazioni
    h += "<div class='imp'><h3>Impostazioni</h3><form method='post' action='/sensore'>Termometro<div class='r' style='margin-top:6px'><select name='s'>";
    for (int i = 0; i < nSens; i++) {
      h += "<option value='" + sensIds[i] + "'" + (sensIds[i] == sensorId ? " selected" : "") + ">" +
           sensNomi[i] + " - " + String(sensTemp[i], 1) + " &deg;C</option>";
      svuota(false);
    }
    h += "</select><button class='sec'>Usa questo</button></div></form>";
    h += "<form method='post' action='/aggiorna'><button class='sec'>Aggiorna elenco termometri</button></form>";
    h += "<form method='post' action='/opzioni'><div class='op'>"
         "<label>Antigelo con la stufa spenta (&deg;C)</label><input type='number' name='antigelo' step='0.5' min='5' max='15' value='" + String(antigelo, 1) + "'>"
         "<label>Avviso se la stanza scende sotto (&deg;C)</label><input type='number' name='allarme' step='0.5' min='0' max='25' value='" + String(allarmeMin, 1) + "'>"
         "<label>Prezzo energia (&euro;/kWh)</label><input type='number' name='prezzo' step='0.001' min='0' max='2' value='" + String(prezzo, 3) + "'>"
         "<label><input type='checkbox' name='ant'" + (anticipoOn ? " checked" : "") + "> Avvio anticipato</label><span></span>"
         "<label><input type='checkbox' name='fin'" + (finestraOn ? " checked" : "") + "> Pausa se la finestra &egrave; aperta</label><span></span>"
         "</div><button class='sec'>Salva impostazioni</button></form>";
    svuota(false);
    h += "<p>Telegram: " + (tgOwner.length() ? "collegato a " + tgOwner : String("scrivi /start al bot")) + "</p>";
    if (tgOwner.length()) h += "<form method='post' action='/tgreset'><button class='sec'>Scollega Telegram</button></form>";
    h += "<p>MQTT: " + (!mqAbilitato() ? String("non configurato")
                        : mqtt.connected() ? String("collegato")
                        : "non collegato (" + mqMotivo + ")") + "</p>";
    h += String("<form method='post' action='/attivo'><button class='sec'>") +
         (attivo ? "Spegni controllo automatico" : "Riaccendi controllo automatico") + "</button></form>";
    svuota(false);
    // diagnostica
    h += "<h3 style='margin-top:16px'>Diagnostica</h3><div class='kv' style='font-size:14px'>"
         "<span>Firmware</span><b>" FW_VERSION "</b>"
         "<span>Versione disponibile</span><b>" + (verDisponibile.length() ? verDisponibile : String("--")) + "</b>"
         "<span>Aggiornamento</span><b>" + aggStato + "</b>"
         "<span>IP</span><b>" + WiFi.localIP().toString() + "</b>"
         "<span>Segnale Wi-Fi</span><b>" + String(WiFi.RSSI()) + " dBm</b>"
         "<span>Acceso da</span><b>" + durataTesto(millis() / 1000UL) + "</b>"
         "<span>Memoria libera</span><b>" + String(ESP.getFreeHeap()) + " B</b>"
         "<span>Memoria minima</span><b>" + String(ESP.getMinFreeHeap()) + " B</b>"
         "<span>Ultimo riavvio</span><b>" + motivoReset() + "</b>"
         "<span>Stufa Mill</span><b>" + (millOk() ? "ok" : "non risponde") + "</b>"
         "<span>DIRIGERA</span><b>" + (dirigeraOk() ? "ok" : "non risponde") + "</b>"
         "<span>Riconnessioni MQTT</span><b>" + String(mqRiconnessioni) + "</b>"
         "<span>Ultimo errore</span><b>" + (ultimoErrore.length() ? durataTesto(ultimoErroreEta()) + " fa" : String("nessuno")) + "</b>"
         "</div>";
    svuota(false);
  }
  if (ultimoErrore.length())
    h += "<p class='err'>Ultimo errore (" + erroreOra + "): " + ultimoErrore + "</p>";
  if (!token.isEmpty()) h += "</div>";
  h += "</div></body></html>";
  svuota(true);
  server.sendContent("");   // fine della risposta a blocchi
}

void redirectHome() { server.sendHeader("Location", "/"); server.send(303); }

void setupWeb() {
  server.on("/", HTTP_GET, paginaHome);
  server.on("/abbina", HTTP_POST, []() {
    server.send(200, "text/html", "<meta charset='utf-8'><p>Premi ora il pulsante sul retro del DIRIGERA. "
                                  "Torna alla <a href='/'>pagina principale</a> tra un minuto.</p>");
    abbinaDirigera();
    trovaSensore();
  });
  server.on("/sensore", HTTP_POST, []() {
    String id = server.arg("s");
    for (int i = 0; i < nSens; i++) {
      if (sensIds[i] == id) {
        sensorId = id; sensorName = sensNomi[i];
        prefs.putString("sensor", id);
        tempStanza = NAN; umidita = NAN; ultimaLettura = 0; ultimoPoll = 0;
      }
    }
    redirectHome();
  });
  server.on("/aggiorna", HTTP_POST, []() { trovaSensore(); redirectHome(); });
  server.on("/temp", HTTP_POST, []() {
    float c = server.arg("c").toFloat(), s = server.arg("s").toFloat(), a = server.arg("a").toFloat();
    if (c >= 5 && c <= 28) { tComfort = c; prefs.putFloat("tC", c); }
    if (s >= 5 && s <= 28) { tSonno = s; prefs.putFloat("tS", s); }
    if (a >= 5 && a <= 28) { tAssente = a; prefs.putFloat("tA", a); }
    ultimoPoll = 0;
    redirectHome();
  });
  server.on("/sost", HTTP_POST, []() {
    String m = server.arg("m");
    if (m == "X") cmdSpenta(true);
    else {
      if (stufaSpenta) cmdSpenta(false);
      impostaSost(m.length() == 1 ? m[0] : 0);
    }
    ultimoPoll = 0;
    redirectHome();
  });
  server.on("/prog", HTTP_POST, []() {
    bool tuttiValidi = true;
    for (int g = 0; g < 7; g++) {
      String s = server.arg("d" + String(g));
      s.trim(); s.toUpperCase();
      if (progValido(s)) { prog[g] = s; prefs.putString(("p" + String(g)).c_str(), s); }
      else { tuttiValidi = false; segnalaErrore("Programma", String("programma di ") + GIORNI[g] + " non valido, non salvato"); }
    }
    if (tuttiValidi) erroreRisolto("Programma");
    ultimoPoll = 0;
    redirectHome();
  });
  server.on("/attivo", HTTP_POST, []() {
    impostaAttivo(!attivo);
    redirectHome();
  });
  server.on("/opzioni", HTTP_POST, []() {
    bool tutto = true;
    auto prova = [&tutto](const String &r) { if (!esitoOk) { tutto = false; segnalaErrore("Impostazioni", r); } };
    if (server.hasArg("antigelo")) prova(cmdAntigelo(server.arg("antigelo")));
    if (server.hasArg("allarme")) prova(cmdAllarme(server.arg("allarme")));
    if (server.hasArg("prezzo")) prova(cmdPrezzo(server.arg("prezzo")));
    prova(cmdAnticipo(server.hasArg("ant") ? "on" : "off"));
    prova(cmdFinestra(server.hasArg("fin") ? "on" : "off"));
    if (tutto) erroreRisolto("Impostazioni");
    mqForzaPubblica = true;
    redirectHome();
  });
  // storico in JSON (stesso formato del topic MQTT "storia")
  server.on("/storia", HTTP_GET, []() {
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "application/json", "");
    BloccoPrint b([](const uint8_t *p, size_t l) { server.sendContent((const char *)p, l); });
    storiaScrivi(b);
    b.svuota();
    server.sendContent("");
  });
  server.on("/diag", HTTP_GET, []() {
    JsonDocument d; diagJson(d);
    String s; serializeJson(d, s);
    server.send(200, "application/json", s);
  });
  server.on("/settimana", HTTP_GET, []() {
    JsonDocument d; settimanaJson(d);
    String s; serializeJson(d, s);
    server.send(200, "application/json", s);
  });
  server.on("/tgreset", HTTP_POST, []() {
    tgOwner = ""; prefs.remove("tgOwner");
    redirectHome();
  });
  server.begin();
}

// ---------------------------------------------------------------- AGGIORNAMENTO VIA WI-FI (OTA)
// Durante il caricamento (circa 20-30 s) il resto e' fermo: la stufa resta all'ultima temperatura inviata.
// Al termine l'ESP32 si riavvia e riprende il controllo da solo.
void otaSetup() {
  if (otaPass.isEmpty()) { Serial.println("OTA disattivato (password OTA vuota)"); return; }
  ArduinoOTA.setHostname("stufa-camera");
  ArduinoOTA.setPassword(otaPass.c_str());
  ArduinoOTA.onStart([]() {
    Serial.println("[OTA] aggiornamento in corso");
    salvaTutto();
    // libera memoria: chiude le connessioni TLS
    if (mqtt.connected()) mqtt.disconnect();
    mqClient.stop(); tgReset(); dgClient.stop();
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { esp_task_wdt_reset(); });
  ArduinoOTA.onEnd([]() { Serial.println("[OTA] completato, riavvio"); });
  ArduinoOTA.onError([](ota_error_t e) {
    Serial.printf("[OTA] errore %u\n", e);
    segnalaErrore("OTA", "aggiornamento via Wi-Fi non riuscito (errore " + String(e) + ")");
  });
  ArduinoOTA.begin();
  Serial.println("OTA pronto (stufa-camera)");
}

// ---------------------------------------------------------------- AVVIO
void setup() {
  Serial.begin(115200);
  prefs.begin("stufa", false);
  segretiCarica();
  settCarica();
  token = prefs.getString("token", "");
  sensorId = prefs.getString("sensor", "");
  tComfort = prefs.getFloat("tC", 20.0);
  tSonno = prefs.getFloat("tS", 18.0);
  tAssente = prefs.getFloat("tA", 18.0);
  for (int g = 0; g < 7; g++) {
    String k = "p" + String(g);
    prog[g] = prefs.isKey(k.c_str()) ? prefs.getString(k.c_str(), "") : "";
    if (!progValido(prog[g])) prog[g] = g < 5 ? PROG_FERIALE : PROG_FESTIVO;
  }
  attivo = prefs.getBool("attivo", true);
  tgOwner = prefs.isKey("tgOwner") ? prefs.getString("tgOwner", "") : "";
  if (!attivo) stato = MANUALE;
  antigelo = prefs.getFloat("antig", 7.0);
  if (prefs.isKey("vac")) prefs.remove("vac");   // r18: vacanza tolta
  anticipoOn = prefs.getBool("antic", true);
  finestraOn = prefs.getBool("finOn", true);
  prezzo = prefs.getFloat("prezzo", 0.33);
  allarmeMin = prefs.getFloat("allMin", 15.0);
  // Fuori casa automatico rimosso dalla r12: cancella i vecchi dati (compreso il canale)
  for (const char *k : {"ntfyCh", "ntfyId", "fuori", "presOn"}) if (prefs.isKey(k)) prefs.remove(k);
  stufaSpenta = prefs.getBool("spenta", false);
  limiteOn = prefs.getBool("limOn", true);
  sogliaW = prefs.getInt("limSog", 3200);
  rientroW = prefs.getInt("limRie", 2800);
  potNormale = prefs.getInt("potNorm", 90);
  pidOn = prefs.getBool("pidOn", true);
  riepilogoOn = prefs.getBool("riepOn", true);
  // r13 salvava la tenuta imparata (quasi sempre di notte a 18 °C) in "pidTen": diventa quella a 18 °C
  if (!prefs.isKey("pidT18") && prefs.isKey("pidTen")) prefs.putFloat("pidT18", prefs.getFloat("pidTen", 45.0f));
  if (prefs.isKey("pidTen")) prefs.remove("pidTen");
  pidTenuta18 = constrain(prefs.getFloat("pidT18", 45.0f), 5.0f, 90.0f);
  pidTenuta = tenutaPer(19.0f);
  if (prefs.isKey("eOggi")) {
    whOggi = prefs.getDouble("eOggi", 0);
    whIeri = prefs.getDouble("eIeri", 0);
    eGiorno = prefs.getLong("eGiorno", 0);
  }
  if (prefs.isKey("velS")) prefs.remove("velS");   // campioni delle versioni fino alla r12: falsati dalle ore di mantenimento col PID
  // la r13 toglieva 10 minuti dalla durata: i suoi campioni (salite di circa 0,7 °C) vengono ricalcolati una volta
  if (prefs.isKey("velS2") && !prefs.isKey("velS3")) {
    float v[VEL_N]; int n = min((int)(prefs.getBytes("velS2", v, sizeof(v)) / sizeof(float)), VEL_N);
    for (int i = 0; i < n; i++) v[i] = constrain(1.0f / (1.0f / v[i] + 10.0f / 60 / 0.7f), 0.3f, 5.0f);
    if (n > 0) prefs.putBytes("velS3", v, sizeof(float) * n);
    prefs.remove("velS2");
  }
  if (prefs.isKey("velS3")) {
    velN = min((int)(prefs.getBytes("velS3", velCampioni, sizeof(velCampioni)) / sizeof(float)), VEL_N);
    if (velN > 0) { float s = 0; for (int i = 0; i < velN; i++) s += velCampioni[i]; velocita = s / velN; }
  }
  for (float &x : letture) x = NAN;
  Serial.printf("Avvio: firmware %s, motivo del reset = %s, segreti %s\n", FW_VERSION, motivoReset(),
                segretiMigrati ? "salvati in memoria da config.h" : "gia' in memoria");

  dgRicrea();                         // client TLS dell'hub
  if (prefs.isKey("rRiav")) { riavvioCausa = prefs.getString("rRiav", ""); prefs.remove("rRiav"); }
  tgClient.setInsecure();
  tgClient.setHandshakeTimeout(8);

  WiFi.mode(WIFI_STA);
  WiFi.setHostname("stufa-camera");
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  Serial.print("Connessione al Wi-Fi");
  // al massimo 3 minuti di attesa, poi riavvio (prima restava qui per sempre)
  while (WiFi.status() != WL_CONNECTED) {
    delay(500); Serial.print(".");
    if (millis() > 180000UL) { prefs.putString("rRiav", "Wi-Fi non collegato per 3 minuti dopo l'avvio"); ESP.restart(); }
  }
  Serial.printf("\nCollegato. Apri http://%s nel browser\n", WiFi.localIP().toString().c_str());
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
  setupWeb();
  mqSetup();
  Serial.println(mqAbilitato() ? "MQTT configurato" : "MQTT non configurato (MQTT_HOST vuoto)");
  otaSetup();
  millUltimoOk = dgUltimoOk = millis();
  // watchdog hardware sul task del loop: se il loop resta fermo 60 s l'ESP32 si riavvia da solo
  esp_task_wdt_init(60, true);
  esp_task_wdt_add(NULL);
}

// ---------------------------------------------------------------- AUTOCONTROLLO
// Riavvio se il Wi-Fi o l'MQTT restano giu' per piu' di 5 minuti, o se la memoria resta troppo bassa per 2 minuti.
unsigned long wifiGiuDa = 0, mqGiuDa = 0, memBassaDa = 0;
void riavvioDiSicurezza(const String &causa) {
  if (riavvioAlle) return;
  Serial.println("[SICUREZZA] " + causa);
  prefs.putString("rRiav", causa);
  richiediRiavvio();
}
void autocontrollo(bool wifiOk) {
  static unsigned long ultimo = 0;
  if (millis() - ultimo < 1000UL) return;
  ultimo = millis();
  if (!wifiOk) { if (!wifiGiuDa) wifiGiuDa = millis(); } else wifiGiuDa = 0;
  if (wifiGiuDa && millis() - wifiGiuDa > 300000UL) {
    // senza rete il riavvio "morbido" non serve: si riavvia subito
    prefs.putString("rRiav", "Wi-Fi scollegato da oltre 5 minuti");
    salvaTutto(); delay(200); ESP.restart();
  }
  if (wifiOk && mqAbilitato() && !mqtt.connected()) { if (!mqGiuDa) mqGiuDa = millis(); } else mqGiuDa = 0;
  if (mqGiuDa && millis() - mqGiuDa > 300000UL) riavvioDiSicurezza("MQTT scollegato da oltre 5 minuti (" + mqMotivo + ")");
  bool bassa = ESP.getFreeHeap() < 35000 || ESP.getMaxAllocHeap() < 20000;
  if (bassa) { if (!memBassaDa) memBassaDa = millis(); } else memBassaDa = 0;
  if (memBassaDa && millis() - memBassaDa > 120000UL)
    riavvioDiSicurezza("memoria troppo bassa (libera " + String(ESP.getFreeHeap() / 1024) + " KB, blocco " +
                       String(ESP.getMaxAllocHeap() / 1024) + " KB)");
}

bool avvioAvvisato = false;
int avvioTentativi = 0;

void loop() {
  esp_task_wdt_reset();
  server.handleClient();
  posizioneLoop();
  if (otaPass.length()) ArduinoOTA.handle();
  riavvioLoop();
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  autocontrollo(wifiOk);
  if (!wifiOk) {
    static unsigned long ultimoReconnect = 0;
    mqDisconnessoDa = 0;
    if (millis() - ultimoReconnect > 15000UL) { ultimoReconnect = millis(); WiFi.reconnect(); }
    delay(200);
    return;
  }
  if (ultimoPoll == 0 || millis() - ultimoPoll > POLL_SECONDI * 1000UL) {
    ultimoPoll = millis();
    dgRiprovaAlle = 0; dgTentativo = 0;
    ciclo();
    esp_task_wdt_reset();
  } else if (dgRiprovaAlle && (long)(millis() - dgRiprovaAlle) >= 0) {
    dgRiprovaAlle = 0;
    ciclo();   // nuovo tentativo di lettura del termometro
  }
  // le operazioni meno importanti (controllo versione) aspettano se c'e' una lettura da ripetere
  // o se la memoria e' troppo frammentata: il termometro ha la precedenza
  if (dgPausaSecondarie && millis() - dgPausaSecondarie > 300000UL) dgPausaSecondarie = 0;
  bool secondarieOk = !riavvioAlle && !aggDaFare && !dgRiprovaAlle && !dgPausaSecondarie && ESP.getMaxAllocHeap() >= 40000;
  if (ultimoMinuto == 0 || millis() - ultimoMinuto >= 60000UL) {
    ultimoMinuto = millis();
    campiona();
  }
  if (millis() - ultimoTg > tgIntervallo()) {
    ultimoTg = millis();
    tgPoll();
    esp_task_wdt_reset();
    // avviso di riavvio, una volta, appena ci sono ora esatta e Telegram (al massimo 5 tentativi)
    struct tm t;
    if (!avvioAvvisato && tgPronto && tgOwner.length() && oraLocale(t)) {
      avvioTentativi++;
      if (tgInvia(tgOwner, String("ESP32 stufa riavviato\nMotivo: ") + (riavvioCausa.length() ? riavvioCausa : String(motivoReset())) +
                               "\nFirmware: " FW_VERSION) || avvioTentativi >= 5)
        avvioAvvisato = true;
    }
  }
  mqLoop();
  esp_task_wdt_reset();
  tyLoop();
  limiteLoop();
  casaPubblicaSeServe();
  esp_task_wdt_reset();
  aggLoop();
  esp_task_wdt_reset();
  if (secondarieOk) aggControllaLoop();
}
