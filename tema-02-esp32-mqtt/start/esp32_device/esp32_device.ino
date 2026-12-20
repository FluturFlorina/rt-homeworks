// Device-ul IoT din tema 01, de data aceasta pe un ESP32-C3 Super Mini.
//
// Aceeași logică și același protocol ca device-simulator din tema 01, cu trei
// taskuri FreeRTOS în loc de trei thread-uri Java:
//
//   task periodic --(coada de alarme)--> task sporadic
//        |                                     |
//        +---- telemetry ---> MQTT <--- alarm -+
//                              |
//                          commands --> command_received() --(coada de comenzi)--> task aperiodic ---> status
//
// Gata implementate (nu trebuie modificate):
//   config.h         setările: Wi-Fi, broker, STUDENT, valorile inițiale; DEVICE_ID
//                    se citește din adresa MAC a plăcii
//   connection.h/cpp Wi-Fi, ora exactă (SNTP), clientul MQTT, mqtt_publish(), epoch_ms()
//
// Așa cum este, schița se conectează la Wi-Fi și la broker și afișează pe
// Serial comenzile primite. Taskurile le scrieți voi: TODO 0 ... TODO 3.
// Exemplele de pornire sunt în laboratorul 0 din rt-labs-esp32c3; vezi
// exemple/README.md din folderul temei.
//
// Placa: ESP32C3 Dev Module, USB CDC On Boot: Enabled. Serial Monitor: 115200 baud.

#include "config.h"
#include "connection.h"

// Structuri pentru cozile FreeRTOS (elementele se copiază prin valoare, nu pointeri)
struct AlarmEvent {
    float temperature;
    float threshold;
};

struct CommandEvent {
    char text[COMMAND_MAX_LEN];
};

// Cozile FreeRTOS
QueueHandle_t g_alarm_queue = NULL;
QueueHandle_t g_command_queue = NULL;

// Variabile globale partajate între taskul periodic și cel aperiodic (volatile)
volatile uint32_t g_period_ms = PERIOD_MS_INITIAL;
volatile float g_threshold = THRESHOLD_INITIAL;

// Temperatura cipului, în °C, de la senzorul intern al ESP32-C3.
// Este temperatura siliciului, nu a camerei: imediat după pornirea Wi-Fi-ului
// poate fi în jur de 50 °C, apoi scade în câteva minute spre 35-40 °C.
// Rezoluția este de aproximativ 1 °C. Ca să provocați alarme, puneți pragul
// cu SET_THRESHOLD cu un grad sub valoarea citită.
float read_temperature(void) {
    return temperatureRead();
}

// TODO 1: TASK PERIODIC, cu perioada T (inițial PERIOD_MS_INITIAL).
//   Fiecare job:
//   - citește temperatura: read_temperature()
//   - publică telemetria: mqtt_publish("telemetry", "deviceId;timestamp;temperatura")
//     (timestamp = epoch_ms(), tipărit cu %lld; temperatura cu "%.2f")
//   - dacă temperatura depășește pragul (inițial THRESHOLD_INITIAL), pune
//     un eveniment în coada de alarme, fără să se blocheze (timeout 0).
//     Taskul periodic NU tratează alarma: o tratează taskul sporadic.
//   Eliberările respectă grila r_k = r_0 + kT: folosiți așteptare absolută
//   (xTaskDelayUntil), nu relativă (delay, vTaskDelay), ca să nu apară derivă.
//   Perioada și pragul se schimbă prin comenzi (taskul aperiodic), deci sunt
//   variabile globale volatile, citite la fiecare job.
void periodic_task(void* pvParameters) {
    (void)pvParameters;
    TickType_t last_wake = xTaskGetTickCount();
    char payload[128];

    for (;;) {
        uint32_t period = g_period_ms;
        float threshold = g_threshold;
        float temp = read_temperature();

        snprintf(payload, sizeof(payload), "%s;%lld;%.2f",
                 DEVICE_ID, (long long)epoch_ms(), temp);
        mqtt_publish("telemetry", payload);
        Serial.printf("[periodic] telemetry: %s\n", payload);

        if (temp > threshold) {
            AlarmEvent ev = { temp, threshold };
            // Timeout 0: taskul periodic nu se blochează dacă coada e plină
            if (xQueueSend(g_alarm_queue, &ev, 0) != pdTRUE) {
                Serial.println("[periodic] coada de alarme este plină, eveniment pierdut");
            }
        }

        // Așteptare absolută pe grila de eliberări (fără derivă)
        xTaskDelayUntil(&last_wake, pdMS_TO_TICKS(period));
    }
}

// TODO 2: TASK SPORADIC, tratează alarmele de temperatură.
//   - așteaptă un eveniment din coada de alarme
//   - dacă de la ultima alarmă publicată au trecut mai puțin de
//     MIN_INTERARRIVAL_MS, respinge evenimentul (afișați un mesaj pe Serial)
//   - altfel publică: mqtt_publish("alarm", "deviceId;timestamp;temperatura;prag")
//   Pentru intervale folosiți un timp monoton, millis(), nu epoch_ms().
void sporadic_task(void* pvParameters) {
    (void)pvParameters;
    AlarmEvent ev;
    uint32_t last_alarm_ms = 0;
    bool has_sent_alarm = false;
    char payload[128];

    for (;;) {
        if (xQueueReceive(g_alarm_queue, &ev, portMAX_DELAY) == pdTRUE) {
            uint32_t now = millis();
            if (has_sent_alarm && (now - last_alarm_ms < MIN_INTERARRIVAL_MS)) {
                Serial.printf("[sporadic] alarmă respinsă (prea devreme: temp=%.2f, prag=%.2f)\n",
                              ev.temperature, ev.threshold);
                continue;
            }

            has_sent_alarm = true;
            last_alarm_ms = now;

            snprintf(payload, sizeof(payload), "%s;%lld;%.2f;%.2f",
                     DEVICE_ID, (long long)epoch_ms(), ev.temperature, ev.threshold);
            mqtt_publish("alarm", payload);
            Serial.printf("[sporadic] alarmă publicată: %s\n", payload);
        }
    }
}


// TODO 3: TASK APERIODIC, execută comenzile primite de la business service.
//   Comenzile ajung în command_received() (mai jos), care le pune în coada de
//   comenzi; fiecare comandă eliberează un job al taskului:
//     SET_INTERVAL <ms>       schimbă perioada T a taskului periodic
//     SET_THRESHOLD <valoare> schimbă pragul de alarmă
//     RESET                   readuce perioada și pragul la valorile inițiale
//     STATUS                  raportează perioada și pragul curente
//   După fiecare comandă publică o confirmare:
//     mqtt_publish("status", "deviceId;timestamp;OK SET_INTERVAL 1000")
//   O comandă necunoscută sau un parametru invalid nu oprește taskul: se
//   publică "ERROR <motiv>".

void aperiodic_task(void* pvParameters) {
    (void)pvParameters;
    CommandEvent cmd;
    char status_msg[160];

    for (;;) {
        if (xQueueReceive(g_command_queue, &cmd, portMAX_DELAY) == pdTRUE) {
            Serial.printf("[aperiodic] execut comanda: %s\n", cmd.text);

            if (strncmp(cmd.text, "SET_INTERVAL ", 13) == 0) {
                long new_interval = atol(cmd.text + 13);
                if (new_interval > 0) {
                    g_period_ms = (uint32_t)new_interval;
                    snprintf(status_msg, sizeof(status_msg), "%s;%lld;OK SET_INTERVAL %ld",
                             DEVICE_ID, (long long)epoch_ms(), new_interval);
                } else {
                    snprintf(status_msg, sizeof(status_msg), "%s;%lld;ERROR invalid interval",
                             DEVICE_ID, (long long)epoch_ms());
                }
            } else if (strncmp(cmd.text, "SET_THRESHOLD ", 14) == 0) {
                float new_threshold = (float)atof(cmd.text + 14);
                g_threshold = new_threshold;
                snprintf(status_msg, sizeof(status_msg), "%s;%lld;OK SET_THRESHOLD %.2f",
                         DEVICE_ID, (long long)epoch_ms(), new_threshold);
            } else if (strcmp(cmd.text, "RESET") == 0) {
                g_period_ms = PERIOD_MS_INITIAL;
                g_threshold = THRESHOLD_INITIAL;
                snprintf(status_msg, sizeof(status_msg), "%s;%lld;OK RESET",
                         DEVICE_ID, (long long)epoch_ms());
            } else if (strcmp(cmd.text, "STATUS") == 0) {
                snprintf(status_msg, sizeof(status_msg), "%s;%lld;OK STATUS interval=%lu threshold=%.2f",
                         DEVICE_ID, (long long)epoch_ms(), (unsigned long)g_period_ms, g_threshold);
            } else {
                snprintf(status_msg, sizeof(status_msg), "%s;%lld;ERROR unknown command: %s",
                         DEVICE_ID, (long long)epoch_ms(), cmd.text);
            }

            mqtt_publish("status", status_msg);
            Serial.printf("[aperiodic] status: %s\n", status_msg);
        }
    }
}

// Apelată de clientul MQTT pentru fiecare comandă primită (vezi connection.h).
void command_received(const char* text) {
    Serial.printf("[mqtt] comandă primită: %s\n", text);
    // TODO 3: puneți comanda în coada de comenzi, fără să vă blocați
    //   (timeout 0). text este valid doar în timpul acestui apel: elementul
    //   cozii trebuie să conțină textul însuși (de exemplu un struct cu
    //   char text[COMMAND_MAX_LEN]), nu un pointer.
    if (g_command_queue == NULL) return;

    CommandEvent cmd;
    strncpy(cmd.text, text, COMMAND_MAX_LEN - 1);
    cmd.text[COMMAND_MAX_LEN - 1] = '\0';
    xQueueSend(g_command_queue, &cmd, 0);
}

void setup() {
    Serial.begin(115200);
    // Fără așteptare la scriere: cu placa la USB, dar fără Serial Monitor deschis,
    // fiecare Serial.printf() ar aștepta până la 2 s să fie citit și ar întârzia
    // taskul care scrie. Așa, textul pe care nu-l citește nimeni se pierde.
    Serial.setTxTimeoutMs(0);
    uint32_t t = millis();
    while (!Serial && millis() - t < 3000) delay(10);  // așteptăm Serial Monitor, cel mult 3 s
    delay(200);
    Serial.println();
    Serial.printf("=== tema 02: STUDENT %s, DEVICE_ID %s ===\n", STUDENT, DEVICE_ID);

    wifi_connect();
    time_sync();

    // TODO 0 (a): creați cele două cozi (xQueueCreate): coada de alarme și
    //   coada de comenzi. Înainte de mqtt_start(): de acolo încolo pot sosi
    //   comenzi, iar command_received() le pune în coada de comenzi.
    g_alarm_queue = xQueueCreate(10, sizeof(AlarmEvent));
    g_command_queue = xQueueCreate(10, sizeof(CommandEvent));

    mqtt_start();

    // TODO 0 (b): porniți cele trei taskuri (xTaskCreate). După mqtt_start(),
    //   ca primele mesaje publicate să nu se piardă. Alegeți prioritățile
    //   între 2 și 19: peste loopTask (1), sub taskurile sistemului pentru
    //   evenimente și Wi-Fi (20, 23). Stiva, în octeți: cel puțin 4096.
    xTaskCreate(periodic_task,  "periodic",  4096, NULL, 5,  NULL);
    xTaskCreate(sporadic_task,  "sporadic",  4096, NULL, 8,  NULL);
    xTaskCreate(aperiodic_task, "aperiodic", 4096, NULL, 10, NULL);
}

void loop() {
    // Totul se face în taskuri: loop() nu are nimic de făcut.
    delay(1000);
}
