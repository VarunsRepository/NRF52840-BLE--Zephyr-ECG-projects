# NRF52840-BLE--Zephyr-ECG-projects
<img width="1600" height="1200" alt="WhatsApp Image 2026-12-02 at 17 33 07" src="https://github.com/user-attachments/assets/24e318b0-69f6-43cd-9e8d-ab7535ddfd1a" />

  
Real-time ECG QRS detection (Pan-Tompkins) on an nRF52840 running Zephyr, streaming heartbeats over BLE to a laptop, phone or Raspberry Pi.

Status: the BLE, interrupt and power-management groundwork is done; the ECG pipeline is next.

Real-time ECG QRS detection (Pan-Tompkins) on an nRF52840 running Zephyr, streaming heartbeats over BLE to a laptop, phone or Raspberry Pi.

**Status:** the BLE, interrupt and power-management groundwork is done; the ECG pipeline is next.

## Updates

| Area | What it does | Status |
|---|---|---|
| LEDs | Four on-board LEDs circle under a Zephyr `k_timer`, independent of the main loop | Done |
| Buttons | Interrupt-driven, debounced via a delayed work item: Button 1 reverses direction, Button 2 speeds up, Button 3 slows down | Done |
| Temperature over BLE | On-chip die temperature as Environmental Sensing (`0x181A`) / Temperature (`0x2A6E`, 0.01 °C, little-endian), with read, notify and a user-description label | Done |
| Windows client | C++/WinRT console app: scans for the board, reads the label, prints live temperatures in °C | Done |
| Low-power mode | Button 4 suspends the UART, stops the LED timer, turns the LEDs off and disables Buttons 1–3; BLE keeps sending the temperature (needs `CONFIG_PM_DEVICE=y`) | Done |
| Coin cell | Runs untethered on a CR2032; first test on the DK lasted about 18 hours (dev-kit overhead) | Optimising |
| Tools | PowerShell serial reader that finds the board's COM port and reconnects automatically | Done |
| ECG pipeline | Recorded ECG (MIT-BIH) over serial, Pan-Tompkins on the chip, beats over BLE | Next |
