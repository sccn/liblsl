// SPDX-License-Identifier: MIT
//
// PlatformIO / Arduino example: stream 4 channels of sine waves over LSL from an ESP32.
//
// Set WIFI_SSID / WIFI_PASSWORD (or WIFI_AP_MODE=1) in platformio.ini, build and flash, then on
// a PC on the same network:
//
//     python -c "import pylsl; i = pylsl.StreamInlet(pylsl.resolve_byprop('name', 'ESP32Sine')[0]); print(i.pull_sample())"
//
// or open the stream in LabRecorder.

#include <Arduino.h>
#include <WiFi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "esp_log.h"
#include "lsl_outlet.h"

#ifndef WIFI_SSID
#define WIFI_SSID "myssid"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "mypassword"
#endif
#ifndef WIFI_AP_MODE
#define WIFI_AP_MODE 1
#endif
#ifndef STREAM_NAME
#define STREAM_NAME "ESP32Sine"
#endif
#ifndef SRATE_HZ
#define SRATE_HZ 250
#endif

namespace
{
constexpr int kChannels = 4;
constexpr double kSrate = SRATE_HZ;
constexpr int kLoopPeriodMs = 20; // push every 20 ms (5 samples per chunk at 250 Hz)
constexpr size_t kMaxChunk = 64;
constexpr double kAmplitude = 32767.0; // full int16 range

lsl_esp_outlet_t *outlet = nullptr;

void StartWifi()
{
    // Wi-Fi power save is turned off below: otherwise the radio sleeps through multicast
    // discovery queries and latency is erratic.
#if WIFI_AP_MODE
    Serial.printf("Test print...\n");
    WiFiClass::mode(WIFI_AP);
    WiFi.setSleep(WIFI_PS_NONE);
    WiFi.softAP(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("Access point '%s' at %s\n", WIFI_SSID, WiFi.softAPIP().toString().c_str());
#else
    WiFiClass::mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("Connecting to '%s'", WIFI_SSID);
    while (WiFiClass::status() != WL_CONNECTED)
    {
        delay(250);
        Serial.print('.');
    }
    WiFi.setSleep(WIFI_PS_NONE);
    Serial.printf("\nConnected, IP %s\n", WiFi.localIP().toString().c_str());
#endif
}

// Produces samples on an exact SRATE grid derived from the start time, so timestamps stay
// accurate however late the task wakes up. With real hardware you would read the ADC's FIFO
// here and timestamp from its data-ready interrupt.
void AcquisitionTask(void *)
{
    static int16_t chunk[kMaxChunk][kChannels];
    const double tStart = lsl_esp_local_clock();
    uint64_t nSent = 0;
    TickType_t wake = xTaskGetTickCount();
    double lastReport = tStart;

    for (;;)
    {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(kLoopPeriodMs));
        const double now = lsl_esp_local_clock();
        const auto due = static_cast<uint64_t>((now - tStart) * kSrate);
        const size_t n =
            std::min(due > nSent ? static_cast<size_t>(due - nSent) : size_t{0}, kMaxChunk);
        if (n == 0)
        {
            continue;
        }

        for (size_t k = 0; k < n; k++)
        {
            const double t = static_cast<double>(nSent + k) / kSrate;
            for (int ch = 0; ch < kChannels; ch++)
            {
                chunk[k][ch] = static_cast<int16_t>(
                    std::lround(kAmplitude * std::sin(2 * M_PI * (1.0 + ch) * t))); // 1-4 Hz
            }
        }
        const double tLast = tStart + (static_cast<double>(nSent + n - 1) / kSrate);
        lsl_esp_push_chunk(outlet, chunk, n, tLast);
        nSent += n;

        if (now - lastReport > 5.0)
        {
            lastReport = now;
            Serial.printf("%llu samples, %d inlet(s), %lu dropped\n",
                static_cast<unsigned long long>(nSent), lsl_esp_have_consumers(outlet),
                static_cast<unsigned long>(lsl_esp_dropped_samples(outlet)));
        }
    }
}
} // namespace

void setup()
{
    Serial.begin(115200);
    delay(200);
    esp_log_level_set("*", ESP_LOG_INFO);
    StartWifi();

    // A source_id that is unique per device lets inlets reconnect to the same board after a
    // restart.
    String mac = WiFi.macAddress();
    mac.replace(":", "");
    static const std::string sourceId = std::string("esp32-") + mac.c_str();

    // name, type, source_id, channel_count, format, nominal_srate; the rest is set below or
    // left at its default
    lsl_esp_outlet_config_t cfg = {
        STREAM_NAME, "Sine", sourceId.c_str(), kChannels, LSL_ESP_INT16, kSrate};
    cfg.hostname = "esp32-lsl";
    cfg.desc_xml = "<channels>"
                   "<channel><label>S1</label><unit>au</unit></channel>"
                   "<channel><label>S2</label><unit>au</unit></channel>"
                   "<channel><label>S3</label><unit>au</unit></channel>"
                   "<channel><label>S4</label><unit>au</unit></channel>"
                   "</channels>"
                   "<acquisition><manufacturer>Espressif</manufacturer></acquisition>";
    cfg.task_core = 0; // network tasks on core 0 (single-core chips ignore this)
    outlet = lsl_esp_outlet_create(&cfg);
    if (outlet == nullptr)
    {
        Serial.println("could not create the outlet");
        return;
    }
    Serial.printf("LSL stream '%s' (uid %s)\n", cfg.name, lsl_esp_outlet_uid(outlet));

    xTaskCreatePinnedToCore(AcquisitionTask, "acquisition", 4096, nullptr, tskIDLE_PRIORITY + 2,
        nullptr, portNUM_PROCESSORS > 1 ? 1 : 0);
}

void loop() { vTaskDelay(portMAX_DELAY); }
