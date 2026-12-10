// Config della build pubblica (firmware su GitHub): i segreti sono vuoti, l'ESP32 usa quelli gia' salvati in memoria.
// Generato da config.h togliendo i valori di: WIFI_SSID, WIFI_PASSWORD, TELEGRAM_TOKEN, MQTT_USER, MQTT_PASS, OTA_PASSWORD
// ===== Impostazioni da compilare prima di caricare lo sketch =====
#pragma once

// Wi-Fi di casa (rete a 2,4 GHz: l'ESP32 non vede il 5 GHz)
#define WIFI_SSID ""   // segreto: letto dalla memoria dell'ESP32
#define WIFI_PASSWORD ""   // segreto: letto dalla memoria dell'ESP32

// Indirizzo IP dell'hub IKEA DIRIGERA (lo trovi nel router)
#define DIRIGERA_IP    "192.168.2.248"

// Indirizzo IP della stufa Mill (lo trovi nel router o nell'app Mill)
#define MILL_IP        "192.168.2.129"

// Nome del sensore TIMMERFLOTTE come appare nell'app IKEA Home smart.
// Lascia "" per usare il primo sensore di temperatura trovato.
#define SENSOR_NAME    ""

// Temperatura desiderata di partenza (si cambia poi dalla pagina web)
#define DEFAULT_TARGET 20.0

// Isteresi: accende sotto (target - ISTERESI_BASSA), spegne sopra (target + ISTERESI_ALTA)
#define ISTERESI_BASSA 0.3
#define ISTERESI_ALTA  0.2

// Temperature inviate alla stufa
#define MILL_SP_RISCALDA 30.0   // "scalda": la stufa va al massimo
#define MILL_SP_RIPOSO    5.0   // "riposo": la stufa resta spenta (antigelo)

// Ogni quanti secondi leggere il termometro
#define POLL_SECONDI 60

// Se il termometro non risponde per questi minuti, la stufa torna
// a regolarsi da sola al valore target (modalità sicura)
#define TIMEOUT_SENSORE_MIN 15

// Bot Telegram (creato con @BotFather). Risponde solo alla prima chat che scrive /start.
#define TELEGRAM_TOKEN ""   // segreto: letto dalla memoria dell'ESP32
// Ogni quanti secondi controllare i messaggi Telegram
#define TG_SECONDI 3

// MQTT cloud (es. EMQX Cloud Serverless, TLS). Lascia MQTT_HOST "" per disattivare l'MQTT.
#define MQTT_HOST "q636c0ef.ala.eu-central-1.emqxsl.com"   // EMQX Cloud Serverless
#define MQTT_PORT 8883
#define MQTT_USER ""   // segreto: letto dalla memoria dell'ESP32
#define MQTT_PASS ""   // segreto: letto dalla memoria dell'ESP32
#define MQTT_BASE "stufa/camera"  // radice dei topic
// Certificato radice del broker: MQTT_CA_TUTTI (ISRG Root X1 + DigiCert Global Root G2),
// oppure solo MQTT_CA_DIGICERT_G2 (EMQX) o MQTT_CA_ISRG_X1 (Let's Encrypt, HiveMQ)
#define MQTT_CA MQTT_CA_DIGICERT_G2   // verificato: il broker EMQX usa DigiCert Global Root G2

// Aggiornamento del firmware via Wi-Fi (OTA). Lascia OTA_PASSWORD "" per disattivarlo.
#define OTA_PASSWORD ""   // segreto: letto dalla memoria dell'ESP32

// Misuratore di potenza della casa (Tuya, protocollo locale 3.5). Vuoti = funzione limite disattivata.
#define TUYA_CASA_IP  ""
#define TUYA_CASA_ID  ""   // segreto: letto dalla memoria dell'ESP32
#define TUYA_CASA_KEY ""   // segreto: letto dalla memoria dell'ESP32

