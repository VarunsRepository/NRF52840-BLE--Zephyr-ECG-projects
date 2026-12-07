// ble_temp.cpp - Windows BLE receiver for the nRF52840-DK "nRF-Temp" board.
//
// Works with both firmware modes:
//   * Normal mode: the board advertises (connectable) with the temperature
//     inside the advertisement, and accepts a connection.
//   * LE mode:     the board is a beacon (non-connectable) that only
//     broadcasts the temperature, every 2 s.
//
// By default this program just LISTENS (Observer role): it reads the
// temperature straight out of the advertisements, so it works in both modes
// without ever connecting.
//
// With --connect it also CONNECTS when the board is connectable (Central
// role): reads the label, subscribes to notifications, and when the
// connection drops (e.g. Button 4 puts the board in LE mode) it goes back
// to listening by itself, and reconnects when the board is connectable again.
//
// Build (Developer PowerShell for VS 2022):
//     cl /std:c++20 /EHsc /W4 /permissive- ble_temp.cpp
// Run:
//     .\ble_temp.exe              listen only (beacon + advert readings)
//     .\ble_temp.exe --connect    listen, and connect when possible
// Quit: press Enter (or q).
//
// Licence: MIT

// ---- Windows (C++/WinRT) headers: come with the Windows SDK ----
#include <winrt/Windows.Foundation.h>             // WinRT basics: init_apartment(), hstring, to_string(),
                                                  // hresult_error, IInspectable, and .get() on ...Async() calls
#include <winrt/Windows.Foundation.Collections.h> // lists WinRT hands back: Services(), DataSections() ...
#include <winrt/Windows.Devices.Bluetooth.h>      // the device itself: BluetoothLEDevice, BluetoothUuidHelper
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>          // scanning (Observer role)
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h> // GATT (Central role)
#include <winrt/Windows.Storage.Streams.h>        // IBuffer + DataReader: unpacking raw bytes

// ---- Standard C++ headers ----
#include <atomic>     // flags shared between Windows' event threads and main()
#include <chrono>     // timeouts and throttling
#include <cstdint>    // fixed-size integers
#include <cstdio>     // printf
#include <cstring>    // strcmp
#include <mutex>      // protects the "last printed" state in the scan handler
#include <optional>   // "maybe a temperature" from an advertisement
#include <string>     // std::string
#include <thread>     // std::this_thread::sleep_for
#include <ctime>      // std::time, localtime_s, strftime: wall-clock timestamps

#include <conio.h>    // _kbhit() / _getch(): check the keyboard without blocking (MSVC)

#pragma comment(lib, "windowsapp")   // so you don't need it on the cl command line

// Short aliases instead of "using namespace" (no namespace traps here)
namespace wf      = winrt::Windows::Foundation;
namespace bt      = winrt::Windows::Devices::Bluetooth;
namespace adv     = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace gatt    = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace streams = winrt::Windows::Storage::Streams;

// ---- Settings ----
constexpr char     kDeviceName[]  = "nRF-Temp";   // must match CONFIG_BT_DEVICE_NAME in prj.conf
constexpr uint16_t kEssUuid       = 0x181A;       // Environmental Sensing service
constexpr uint16_t kTempUuid      = 0x2A6E;       // Temperature characteristic
constexpr uint16_t kCudUuid       = 0x2901;       // User Description descriptor (the label)
constexpr auto     kPrintEvery    = std::chrono::seconds(5);   // re-print an unchanged reading this often

// Local wall-clock time as "HH:MM:SS" (the board has no clock of its own)
static std::string now_hms()
{
    std::time_t t = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &t);                 // MSVC's thread-safe localtime
    char buf[9];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &local);
    return buf;
}

// "123456" seconds -> "1d 10:17:36"
static std::string uptime_to_string(uint32_t s)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%ud %02u:%02u:%02u",
                  s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60);
    return buf;
}

// ---- State shared between Windows' event threads and main() ----
static std::atomic<bool> g_quit{false};        // user pressed Enter / q

// Turn the 48-bit Bluetooth address into readable text: "AA:BB:CC:DD:EE:FF"
static std::string mac_to_string(uint64_t a)
{
    char s[18];
    std::snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>((a >> 40) & 0xFF), static_cast<unsigned>((a >> 32) & 0xFF),
                  static_cast<unsigned>((a >> 24) & 0xFF), static_cast<unsigned>((a >> 16) & 0xFF),
                  static_cast<unsigned>((a >> 8) & 0xFF),  static_cast<unsigned>(a & 0xFF));
    return s;
}

// Non-blocking keyboard check: true once Enter or q has been pressed
static bool quit_pressed()
{
    while (_kbhit()) {
        int c = _getch();
        if (c == '\r' || c == '\n' || c == 'q' || c == 'Q') {
            g_quit = true;
        }
    }
    return g_quit;
}

// ---------------------------------------------------------------------------
// Beacon side: read the temperature straight out of an advertisement
// ---------------------------------------------------------------------------

// The firmware puts a Service Data section in every advertisement:
//   bytes 0-1  ESS UUID 0x181A (little-endian)
//   bytes 2-3  temperature, int16, 0.01 C
//   bytes 4-7  board uptime in seconds, uint32   (newer firmware only)
// Older firmware sends only the first 4 bytes, so the uptime is optional.
struct BeaconReading {
    double                  temperature;
    std::optional<uint32_t> uptime_s;
};

// Returns the reading if this advertisement carries one, otherwise nothing.
static std::optional<BeaconReading> beacon_reading(adv::BluetoothLEAdvertisement const& a)
{
    for (auto const& section : a.DataSections()) {
        if (section.DataType() != adv::BluetoothLEAdvertisementDataTypes::ServiceData16BitUuids()) {
            continue;                                          // not Service Data
        }
        auto reader = streams::DataReader::FromBuffer(section.Data());
        reader.ByteOrder(streams::ByteOrder::LittleEndian);
        if (reader.UnconsumedBufferLength() < 4) continue;     // UUID (2) + temperature (2)
        if (reader.ReadUInt16() != kEssUuid) continue;         // not Environmental Sensing

        BeaconReading r{ reader.ReadInt16() / 100.0, std::nullopt };   // 2348 -> 23.48
        if (reader.UnconsumedBufferLength() >= 4) {
            r.uptime_s = reader.ReadUInt32();                  // newer firmware: seconds since boot
        }
        return r;
    }
    return std::nullopt;
}

static bool is_connectable(adv::BluetoothLEAdvertisementType t)
{
    return t == adv::BluetoothLEAdvertisementType::ConnectableUndirected ||
           t == adv::BluetoothLEAdvertisementType::ConnectableDirected;
}

// ---------------------------------------------------------------------------
// Connected side: one session with the board (the previous program's steps)
// ---------------------------------------------------------------------------

// Decode a notification / read: signed 16-bit, little-endian, hundredths of a degree
static void print_notified_temperature(streams::IBuffer const& buffer)
{
    auto reader = streams::DataReader::FromBuffer(buffer);
    reader.ByteOrder(streams::ByteOrder::LittleEndian);
    if (reader.UnconsumedBufferLength() < 2) {
        std::printf("(short packet: %u bytes)\n", reader.UnconsumedBufferLength());
        return;
    }
    std::printf("%s [connected] Temperature: %.2f C\n", now_hms().c_str(), reader.ReadInt16() / 100.0);
}

// Read the label (CUD) the firmware attached to the Temperature characteristic
static void print_label(gatt::GattCharacteristic const& characteristic)
{
    auto descriptors = characteristic.GetDescriptorsForUuidAsync(
                           bt::BluetoothUuidHelper::FromShortId(kCudUuid),
                           bt::BluetoothCacheMode::Uncached).get();
    if (descriptors.Status() != gatt::GattCommunicationStatus::Success || descriptors.Descriptors().Size() == 0) {
        std::printf("No label found - is this the right board/firmware?\n");
        return;
    }
    auto label = descriptors.Descriptors().GetAt(0).ReadValueAsync(bt::BluetoothCacheMode::Uncached).get();
    if (label.Status() != gatt::GattCommunicationStatus::Success) {
        std::printf("Couldn't read the label.\n");
        return;
    }
    auto reader = streams::DataReader::FromBuffer(label.Value());
    reader.UnicodeEncoding(streams::UnicodeEncoding::Utf8);
    std::printf("Sensor says: %s\n",
                winrt::to_string(reader.ReadString(reader.UnconsumedBufferLength())).c_str());
}

// Connect, subscribe, and stay connected until the link drops or the user quits.
// Returns when it's time to go back to scanning.
static void run_session(uint64_t address)
{
    std::printf("Connecting to %s at %s...\n", kDeviceName, mac_to_string(address).c_str());

    auto device = bt::BluetoothLEDevice::FromBluetoothAddressAsync(address).get();
    if (!device) {
        std::printf("Could not open the device.\n");
        return;
    }

    // Set by Windows' thread when the link drops. Only counts once we're subscribed,
    // because Windows may report "disconnected" before it has actually connected.
    std::atomic<bool> subscribed{false};
    std::atomic<bool> lost{false};
    auto status_token = device.ConnectionStatusChanged(
        [&](bt::BluetoothLEDevice const& d, wf::IInspectable const&) {
            if (d.ConnectionStatus() == bt::BluetoothConnectionStatus::Disconnected && subscribed) {
                lost = true;   // only signal here; main() does the work
            }
        });

    // Find the service ("folder") and the characteristic ("file")
    auto services = device.GetGattServicesForUuidAsync(
                        bt::BluetoothUuidHelper::FromShortId(kEssUuid),
                        bt::BluetoothCacheMode::Uncached).get();
    if (services.Status() != gatt::GattCommunicationStatus::Success || services.Services().Size() == 0) {
        std::printf("Environmental Sensing service not found (board busy or out of range?).\n");
        device.ConnectionStatusChanged(status_token);
        device.Close();
        return;
    }
    auto service = services.Services().GetAt(0);

    auto chars = service.GetCharacteristicsForUuidAsync(
                     bt::BluetoothUuidHelper::FromShortId(kTempUuid),
                     bt::BluetoothCacheMode::Uncached).get();
    if (chars.Status() != gatt::GattCommunicationStatus::Success || chars.Characteristics().Size() == 0) {
        std::printf("Temperature characteristic not found.\n");
        service.Close();
        device.ConnectionStatusChanged(status_token);
        device.Close();
        return;
    }
    auto temperature = chars.Characteristics().GetAt(0);

    print_label(temperature);

    auto first = temperature.ReadValueAsync(bt::BluetoothCacheMode::Uncached).get();
    if (first.Status() == gatt::GattCommunicationStatus::Success) {
        print_notified_temperature(first.Value());
    }

    // Subscribe: handler first, then flip the CCC switch on the board
    auto notify_token = temperature.ValueChanged(
        [](gatt::GattCharacteristic const&, gatt::GattValueChangedEventArgs const& args) {
            print_notified_temperature(args.CharacteristicValue());
        });
    auto status = temperature.WriteClientCharacteristicConfigurationDescriptorAsync(
                      gatt::GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
    if (status == gatt::GattCommunicationStatus::Success) {
        subscribed = true;
        std::printf("Subscribed. (Enter or q to quit)\n");

        // Wait for EITHER the link to drop OR the user to quit - checking both, 10x a second
        while (!lost && !quit_pressed()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    } else {
        std::printf("Couldn't enable notifications.\n");
    }

    // Tidy up: unregister handlers, release everything (ends the connection)
    temperature.ValueChanged(notify_token);
    if (!lost) {
        try {
            temperature.WriteClientCharacteristicConfigurationDescriptorAsync(
                gatt::GattClientCharacteristicConfigurationDescriptorValue::None).get();
        } catch (winrt::hresult_error const&) {
            // the link may already be gone - nothing to switch off
        }
    }
    device.ConnectionStatusChanged(status_token);
    service.Close();
    device.Close();

    if (lost) {
        std::printf("[disconnected] Connection lost - back to listening...\n");
    }
}

// ---------------------------------------------------------------------------
// main: listen, and (optionally) connect when the board is connectable
// ---------------------------------------------------------------------------
int main(int argc, char* argv[])
{
    winrt::init_apartment();   // multi-threaded apartment: lets main() block on .get()

    const bool want_connect = (argc > 1 && std::strcmp(argv[1], "--connect") == 0);
    std::printf("Listening for %s%s. (Enter or q to quit)\n",
                kDeviceName, want_connect ? ", connecting when possible" : " (listen only)");

    try {
        while (!g_quit) {
            // ---- 1. Scan (Observer role) ------------------------------------
            adv::BluetoothLEAdvertisementWatcher watcher;
            watcher.ScanningMode(adv::BluetoothLEScanningMode::Active);

            std::atomic<uint64_t> connect_to{0};   // set by the handler when we should connect

            // Throttling state: Windows hands us EVERY advertisement (up to ~30 a second
            // in normal mode), so only print when the value changes or every few seconds.
            std::mutex print_mutex;
            std::optional<double> last_value;
            std::optional<uint32_t> last_uptime;
            auto last_print = std::chrono::steady_clock::now() - kPrintEvery;

            // Runs on a Windows thread for every packet heard: store, print, signal - never block
            auto scan_token = watcher.Received(
                [&](adv::BluetoothLEAdvertisementWatcher const&,
                    adv::BluetoothLEAdvertisementReceivedEventArgs const& args) {
                    if (winrt::to_string(args.Advertisement().LocalName()) != kDeviceName) {
                        return;                                   // not our board
                    }
                    const bool connectable = is_connectable(args.AdvertisementType());

                    if (auto r = beacon_reading(args.Advertisement())) {
                        std::lock_guard<std::mutex> lock(print_mutex);
                        auto now = std::chrono::steady_clock::now();

                        // Uptime going DOWN means the board rebooted (reset button, brown-out...)
                        if (r->uptime_s && last_uptime && *r->uptime_s < *last_uptime) {
                            std::printf("%s *** board restarted (uptime %s -> %s) ***\n",
                                        now_hms().c_str(),
                                        uptime_to_string(*last_uptime).c_str(),
                                        uptime_to_string(*r->uptime_s).c_str());
                        }
                        if (r->uptime_s) {
                            last_uptime = r->uptime_s;
                        }

                        if (!last_value || *last_value != r->temperature || now - last_print >= kPrintEvery) {
                            const int rssi = static_cast<int>(args.RawSignalStrengthInDBm());
                            char rssi_text[16];
                            if (rssi == -127) {
                                std::snprintf(rssi_text, sizeof(rssi_text), "n/a");   // -127 = no RSSI measured
                            } else {
                                std::snprintf(rssi_text, sizeof(rssi_text), "%d dBm", rssi);
                            }
                            std::printf("%s [%s] Temperature: %.2f C  uptime %s  (RSSI %s)\n",
                                        now_hms().c_str(),
                                        connectable ? "advert" : "beacon",
                                        r->temperature,
                                        r->uptime_s ? uptime_to_string(*r->uptime_s).c_str() : "n/a",
                                        rssi_text);
                            last_value = r->temperature;
                            last_print = now;
                        }
                    }

                    if (want_connect && connectable) {
                        connect_to = args.BluetoothAddress();     // main() will connect
                    }
                });
            watcher.Start();

            // Wait until the user quits, or the handler says "connect now"
            while (!quit_pressed() && connect_to == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            watcher.Stop();
            watcher.Received(scan_token);

            // ---- 2. Connect (Central role), then come back here when it ends ----
            if (!g_quit && connect_to != 0) {
                run_session(connect_to);
                if (!g_quit) {
                    // short pause so a refused/failed connection doesn't retry in a tight loop
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }
        }
    }
    catch (winrt::hresult_error const& e) {
        std::fprintf(stderr, "Windows error 0x%08X: %s\n",
                     static_cast<unsigned>(e.code().value), winrt::to_string(e.message()).c_str());
        return 1;
    }

    std::printf("Bye.\n");
    return 0;
}
