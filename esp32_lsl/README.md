# LSL outlet for the ESP32

A small, self-contained implementation of the **outlet** side of the Lab Streaming Layer
protocol for the ESP32. It is not a port of liblsl. It speaks the same wire protocol, so any
normal LSL consumer (pylsl, LabRecorder, liblsl apps) can discover the device, sync clocks
with it and record its data.

The component is about 1,100 lines of C, uses only lwIP sockets, FreeRTOS and `esp_timer`,
and needs no floating point support in `printf`. It builds with PlatformIO on the Arduino
framework (tested with `espressif32@6.5.0`, i.e. Arduino-ESP32 2.0.14 on ESP-IDF 4.4) and as
a plain ESP-IDF component.

## Layout

```
esp32_lsl/
├── components/lsl_outlet/      the outlet library (PlatformIO library and ESP-IDF component)
│   ├── include/lsl_outlet.h    public API
│   ├── lsl_outlet.c            sockets and tasks
│   ├── lsl_proto.c / .h        wire protocol (pure C, no OS dependencies)
├── pio_example/                PlatformIO example (Arduino): 4-channel sine wave stream
├── test/host/                  runs the component on a PC against real liblsl inlets
├── main/, CMakeLists.txt,      plain ESP-IDF example (4-channel sine wave, Wi-Fi station);
│   sdkconfig.defaults          optional, not needed for PlatformIO
├── LICENSE                     MIT
```

## PlatformIO example

`pio_example/` streams 4 channels of sine waves (1–4 Hz, float32, 250 Hz) on the Arduino
framework. It builds for the ESP32, ESP32-S3 and ESP32-C3.

Set the Wi-Fi credentials in `pio_example/platformio.ini` (`WIFI_SSID`, `WIFI_PASSWORD`). By
default the board joins that network; with `WIFI_AP_MODE=1` it starts its own access point
with those credentials instead (the board is then 192.168.4.1).

From a terminal:

```sh
cd esp32_lsl/pio_example
pio run -e esp32-s3-devkitc-1                     # build (also: esp32dev, esp32-c3-devkitm-1)
pio run -e esp32-s3-devkitc-1 -t upload           # build and flash
pio device monitor                                # serial log, 115200 baud
```

From VS Code (PlatformIO IDE): the extension only sees projects that are workspace folders.
Use **File → Add Folder to Workspace…** and add `esp32_lsl/pio_example`, then pick the
environment in the project/environment switcher in the status bar.

Then, on a PC on the same network:

```python
import pylsl
inlet = pylsl.StreamInlet(pylsl.resolve_byprop("name", "ESP32Sine")[0])
print(inlet.pull_sample())
```

## Use the component in a PlatformIO project

Point PlatformIO at the components folder in `platformio.ini` (path relative to the project):

```ini
lib_extra_dirs = esp32_lsl/components
```

and include the header from C or C++ (it has `extern "C"` guards):

```c
#include "lsl_outlet.h"

lsl_esp_outlet_config_t cfg = {
    .name = "MyEEG", .type = "EEG", .source_id = "board-1234",
    .channel_count = 8, .format = LSL_ESP_FLOAT32, .nominal_srate = 250,
};
lsl_esp_outlet_t *outlet = lsl_esp_outlet_create(&cfg);   // after Wi-Fi is up

float sample[8];
/* ... fill sample ... */
lsl_esp_push_sample(outlet, sample, lsl_esp_local_clock());

// or a block of samples, timestamped with the time of the last one
lsl_esp_push_chunk(outlet, block, n_samples, t_last);
```

Create the outlet after the Wi-Fi interface is up: after `WiFi.softAP()` in access point mode,
or after the station has an IP address. The other functions are `lsl_esp_have_consumers`,
`lsl_esp_dropped_samples`, `lsl_esp_outlet_uid` and `lsl_esp_outlet_destroy`. See
`lsl_outlet.h` for details. `pio_example/src/main.cpp` is a complete C++ example.

Build-time option: `-DLSL_ESP_SEND_CHUNK=<bytes>` sets how much is handed to each `send()`
(default 1024). At high data rates a larger value (e.g. 5744, one lwIP send buffer in the
Arduino core) means fewer, fuller TCP segments. The client task's stack grows with it.

On the Arduino framework the lwIP and Wi-Fi settings come precompiled with the core, so
`sdkconfig.defaults` does not apply. The relevant values in the current core are: IGMP on,
`SO_REUSE` on, 16 sockets, TCP send buffer 5744 bytes, MSS 1436, 1 kHz tick.

## What is supported

| Feature | Status |
|---|---|
| Discovery: multicast (239.255.172.215, 224.0.0.183, 224.0.0.1), broadcast, unicast/KnownPeers | ✓ |
| Time synchronization (`LSL:timedata`, used by `time_correction()` and LabRecorder) | ✓ |
| `LSL:shortinfo`, `LSL:fullinfo` (including your `<desc>` metadata) | ✓ |
| Data protocol 1.10, float32 / double64 / int8 / int16 / int32 / int64 | ✓ |
| Several inlets at once (`max_inlets`, default 2) | ✓ |
| Chunks with deduced timestamps (less bandwidth) | ✓ |
| String/marker streams | ✗ |
| Legacy data protocol 1.00, IPv6 | ✗ |
| Full XPath queries | Partly: `field='value'` terms joined with `and` (everything liblsl's `resolve_byprop`, `resolve_stream` and `resolve_streams` produce) |

## Practical notes

- **Wi-Fi power save must be off** (`WiFi.setSleep(WIFI_PS_NONE)` on Arduino,
  `esp_wifi_set_ps(WIFI_PS_NONE)` on ESP-IDF). Otherwise the radio sleeps through multicast
  discovery queries and latency is erratic.
- **If discovery fails**, multicast is probably not getting through (common on guest or
  enterprise networks). On the receiving PC, add the device's IP to `KnownPeers` in
  `lsl_api.cfg`, for example `KnownPeers = {192.168.4.1}`. Discovery then goes over unicast UDP, and streaming is
  plain TCP anyway.
- **Ports:** UDP 16571 (discovery), and UDP + TCP on the first free port from 16572.
- **Timestamps:** stamp samples when they are acquired, using `lsl_esp_local_clock()`
  (microseconds since boot, in seconds). The inlet's time correction maps that clock onto the
  PC's clock and tracks crystal drift.
- **Backpressure:** pushing never blocks. Each inlet has a `buffer_bytes` send buffer
  (default 16 KB). If Wi-Fi stalls long enough to fill it, samples are dropped for that inlet
  and counted in `lsl_esp_dropped_samples()`. The next delivered sample then carries an
  explicit timestamp, so timing stays correct across the gap.
- **Memory:** about 5 KB of stack for the server task, plus about 5 KB + `LSL_ESP_SEND_CHUNK`
  of stack and `buffer_bytes` of heap per connected inlet. The buffer is allocated when the
  inlet connects.
- **Throughput:** LSL sends samples uncompressed: 96 × int16 at 10 kHz is about 15.4 Mbit/s.
  The TCP send buffer (5744 bytes in the Arduino core) limits throughput to roughly
  5744 bytes per round trip, so check `lsl_esp_dropped_samples()` at the target rate. Push in
  chunks (every 5–20 ms) rather than sample by sample at high rates, and allow only as many
  inlets as the link can carry.

## Host test

`test/host` builds the unchanged component sources on macOS or Linux against a small
pthread-based FreeRTOS/ESP-IDF shim, and tests them against real liblsl inlets: discovery
via multicast and broadcast, every value and timestamp for all six formats, time correction,
multiple inlets, and queries. It is a desktop CMake build, not a PlatformIO one, and needs
liblsl. To build liblsl from source:

```sh
git clone --depth 1 https://github.com/sccn/liblsl.git
cmake -S liblsl -B liblsl/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$PWD/lsl-install
cmake --build liblsl/build --target install
```

Then, from the repository root:

```sh
cmake -S esp32_lsl/test/host -B build-esp32-host -DCMAKE_PREFIX_PATH=<liblsl install prefix>
cmake --build build-esp32-host
DYLD_LIBRARY_PATH=<liblsl install prefix>/lib ./build-esp32-host/test_e2e   # macOS
```

On Linux use `LD_LIBRARY_PATH` instead of `DYLD_LIBRARY_PATH`. The test prints `ALL OK` on
success. The `503 Too many inlets` errors in its log are expected: it checks that a third
inlet is refused. To test a different send size, add
`-DCMAKE_C_FLAGS=-DLSL_ESP_SEND_CHUNK=5744` to the first `cmake` line.

## Plain ESP-IDF example (optional)

`main/main.c` is a 4-channel sine wave example for ESP-IDF 5.x that joins an existing Wi-Fi
network as a station. It is not needed for PlatformIO builds.

```sh
cd esp32_lsl
idf.py set-target esp32s3
idf.py menuconfig                # "LSL example": Wi-Fi SSID/password, stream name, rate
idf.py build flash monitor
```

In an ESP-IDF project, point `EXTRA_COMPONENT_DIRS` at `components/lsl_outlet` and add
`lsl_outlet` to your component's `REQUIRES`.

## License

MIT, the same license as [liblsl](https://github.com/sccn/liblsl). See `LICENSE`.
