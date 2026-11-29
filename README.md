# Contour Next One → Nightscout bridge (ESP32-C3 SuperMini)

Sits on a shelf, listens for your Contour Next One over Bluetooth LE, and posts each fingerstick to Nightscout over Wi-Fi. Nothing is compiled in: you set up Wi-Fi with Improv or a setup hotspot, and do the rest in the built-in web page.

## Flashing

**From the command line:**
```bash
~/.platformio/penv/bin/pio run -t upload -t monitor
```
If the upload won't start, hold **BOOT**, tap **RESET**, release BOOT, and try again.

**From a browser (ESP Web Tools + Improv):** every build copies `firmware.factory.bin` into `web/`. Serve that folder and open it in Chrome or Edge:
```bash
cd web && python3 -m http.server 8000
```
Go to http://localhost:8000 and click **Install**. Once it has flashed, it asks for your Wi-Fi (Improv) and gives you a link to the device page. You can also put the `web/` folder on any HTTPS host (GitHub Pages, for example).

## Flash from a browser (GitHub Pages)

A GitHub Actions workflow (`.github/workflows/firmware.yml`) runs on every push to `main` and on every `v*` tag. It builds the firmware and publishes the `web/` folder (the installer page, `manifest.json` and `firmware.factory.bin`) to GitHub Pages. Tagged releases also get the `.bin` attached.

One-time setup after pushing to GitHub: go to **Settings → Pages → Source** and choose **GitHub Actions**. The installer then lives at `https://pandaboy6621.github.io/contour-nightscout-bridge/`. Open it in Chrome or Edge on a desktop, plug in the board and click **Install**. Once it has flashed, Improv asks for your Wi-Fi.

**Putting it on your own website:** paste `web/embed-snippet.html` into the project page. GitHub Pages allows cross-site requests, so the button loads the firmware from Pages, and it always flashes the latest build. Your site has to be served over HTTPS for Web Serial to work.

## Setup

1. **Wi-Fi.** Pick one:
   - **Improv:** ESP Web Tools (above), or any other Improv-serial client over USB.
   - **Hotspot:** with no Wi-Fi saved, or if it can't connect for 30 s, the bridge opens an open hotspot called **`contour-bridge-setup`**. Join it and the setup page should pop up. If it doesn't, browse to http://192.168.4.1. The hotspot shuts itself off a minute after the home network is connected and nobody is using it.
2. **Settings tab** (http://contour-bridge.local): Nightscout URL, access token, upload options, and the **meter's timezone**. The meter stores local time with no zone, so this setting is needed to get the times right. Use **Test connection** to check the token.
3. **Meter tab:** put the meter in Bluetooth pairing mode, press **Scan for meters**, and pick yours. When the meter shows a PIN, a box appears at the top of the page. Enter the PIN within about 30 s. You can also type it into the serial monitor.
4. Take a reading. The meter advertises for a short time afterwards, the bridge syncs, and the reading shows up in Nightscout a few seconds later.

If you leave the meter on **automatic**, the bridge pairs with the first device named `Contour…` (or advertising the glucose service) that it sees.

## Nightscout access token: what permissions it needs

Use an access token instead of your `API_SECRET`. `API_SECRET` gives full admin access.

Nightscout's v1 API checks **read** permission on every request to a collection, uploads included, before it checks **create**. So the built-in `careportal` role (create only) is **not enough**: uploads come back `401 Invalid/Missing`.

1. In Nightscout **Admin Tools**, **Add new Role**, for example `bg-uploader`, with permissions:
   - `api:treatments:read`, `api:treatments:create`: needed for the default "BG Check" upload
   - `api:entries:read`, `api:entries:create`: only if you turn on "Upload as mbg entry"
2. **Add new Subject**, for example `contourbridge`, with role `bg-uploader`. Or edit an existing subject's roles; the token stays the same.
3. Copy the token Nightscout shows (it looks like `contourbridge-1a2b3c4d5e6f7a8b`) into the bridge's settings.

The bridge sends tokens as `?token=…`. Anything else you enter is treated as `API_SECRET` and sent SHA-1 hashed in the `api-secret` header. **Test connection** may show `canRead`/`canWrite: false` even with the right role. Those flags check for read and write access to *everything*, so they're expected to be false for a narrow token.

## How it works

The Contour Next One uses the standard Bluetooth **Glucose Profile** (service `0x1808`). The bridge connects, encrypts the link (bonded after the first PIN pairing), subscribes to Glucose Measurement (`2A18`), Context (`2A34`, for meal markers) and RACP (`2A52`). It then asks for records with a sequence number above the last one uploaded, falling back to "all records" if the meter rejects the filter.

The record position is saved in flash, so readings taken while Wi-Fi or Nightscout is down are uploaded at the next sync. Control-solution tests are skipped, and so is history older than the backfill window when you first pair. Nightscout de-duplicates treatments by time.

## LED (GPIO8)

| Pattern | Meaning |
|---|---|
| Fast blink | Waiting for the pairing PIN |
| Slow blink (1 s) | Setup hotspot is on |
| Solid | Wi-Fi not connected |
| Short blip every 3 s | Running normally |

## Serial commands (115200)

- `123456`: the pairing PIN, while the meter is pairing
- `forget`: clear the meter pairing and record position
- `reset`: erase all settings and restart

## Notes and limitations

- **The meter allows only one paired device at a time.** Pairing it with the bridge may break the Contour Diabetes app's pairing, and the other way round. If the meter forgets the bridge, the bridge drops its stale bond so you can pair again.
- **The web page has no login.** Anyone on your LAN, or on the setup hotspot while it's up, can change the settings. Saved passwords and tokens are never sent back to the page.
- TLS uses `setInsecure()`: the connection is encrypted but Nightscout's certificate isn't checked.
- Uploads are always in mg/dL. Nightscout shows them in your configured units.
- This is a hobby tool, not a medical device.
