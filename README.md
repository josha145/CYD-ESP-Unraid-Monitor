# Unraid Panel (ESP32-32E 2.8" touch display)

<img width="2048" height="878" alt="eca3062b-6928-4220-9ac3-afaddfeff532" src="https://github.com/user-attachments/assets/8752045d-5a9f-453a-94db-52270c7a6913" />

Firmware for the 2.8" ESP32-32E resistive-touch board (LCDWiki E32R28T, "Cheap Yellow Display").
It shows your Unraid server's status and lets you control it, using the GraphQL API built into **Unraid 7.2+**.
(On older versions, install the *Unraid Connect* plugin to get the API.)

**Overview tab:** CPU, RAM and array usage bars, plus uptime, hottest disk, parity status and Docker/VM counts
**Docker tab:** each container with its state and a Start/Stop button (5 per page)
**VMs tab:** each VM with Start/Stop
**Array tab:** each disk with status, temperature and spun-down marker (zz), plus Start/Stop array and parity check (read-only) / cancel

![New UI (rendered mockup)](docs/ui-preview.png)

The interface uses anti-aliased Inter fonts, ring gauges and card layouts, rendered in full 16-bit colour.
Fonts live in `src/fonts/` and can be regenerated in other sizes with `tools/make_vlw_font.py`.

Every action asks you to confirm first. Tap the header bar to open Settings: WiFi/server setup, touch recalibration, colour inversion.

## 1. Make an API key in Unraid
Go to **Settings → Management Access → API → Create API key**.
To control things, give the key the **admin** role, or the permissions for docker, vms, array and info.
If you only want monitoring, a read-only key is enough; the buttons will then show "Failed: ...".

## 2. Get the .bin
**Option A – GitHub (nothing to install):** push this folder to a new GitHub repo.
The included workflow builds it automatically. Open **Actions → latest run → Artifacts** to download
`unraid-panel-ili9341-full.bin` and `unraid-panel-st7789-full.bin`.

**Option B – locally:** install VS Code + PlatformIO, open this folder, then run `pio run -e ili9341 -t upload`.

## 3. Flash
In Chrome or Edge, open https://espressif.github.io/esptool-js/, click **Connect** and choose the board's serial port.
Add the `-full.bin` file at address **0x0**, then click **Program**.
If the screen stays blank or the colours look wrong, try the other build: use **ili9341** for the original board and **st7789** for the newer "-1" version.
If the colours are only inverted, use *Settings → Invert colours* instead of reflashing.

## 4. First boot
1. Tap three crosshairs to calibrate the touchscreen. A stylus works best.
2. On your phone, join the WiFi network **UnraidPanel-Setup**. If a setup page doesn't pop up, open 192.168.4.1.
3. Choose your WiFi network, then enter your Unraid URL (e.g. `http://192.168.1.10`) and the API key.

To get back into setup later, either hold the screen during boot or tap the header and choose *WiFi / server setup*.

## Notes / troubleshooting
- If Unraid forces HTTPS ("Use SSL/TLS: Strict"), use the `https://...myunraid.net` URL or `https://<ip>`.
  The certificate isn't verified.
- "Redirected – try https:// URL" means Unraid redirected the request. Use the https URL.
- The API key is stored on the device in plain text. Use a key with the smallest set of permissions you're comfortable with.
- Stopping the array stops all Docker containers and VMs.
- The serial monitor (115200 baud) prints the URL being used and the free heap.
