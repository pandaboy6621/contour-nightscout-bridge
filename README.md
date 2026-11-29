<h1 align="center">🩸 Contour Bridge</h1>

<p align="center">
  <b>Your Contour Next One fingersticks, in Nightscout, automatically.</b><br>
  A tiny ESP32-C3 sits on a shelf, catches each reading over Bluetooth and uploads it over Wi-Fi.<br>
  No phone app, no cables, no typing numbers in.
</p>

<p align="center">
  <a href="https://liyafixes.dev/contour-nightscout-bridge/"><img src="docs/flash-button.svg" alt="Flash from your browser" width="380"></a>
</p>

<p align="center">
  <img alt="ESP32-C3" src="https://img.shields.io/badge/ESP32--C3-SuperMini-00b4d8?style=flat-square">
  <img alt="Bluetooth LE" src="https://img.shields.io/badge/Bluetooth_LE-Glucose_Profile-0082fc?style=flat-square">
  <img alt="Nightscout" src="https://img.shields.io/badge/Nightscout-v1_API-7b5cff?style=flat-square">
  <img alt="Firmware build" src="https://img.shields.io/github/actions/workflow/status/pandaboy6621/contour-nightscout-bridge/firmware.yml?branch=main&style=flat-square&label=build">
</p>

---

## ✨ What it does

- 🔵 **Catches every reading.** Take a fingerstick and the meter syncs on its own. The reading lands in Nightscout as a **BG Check** a few seconds later.
- 📦 **Never loses one.** It remembers which reading it uploaded last. Anything taken while Wi-Fi or Nightscout was down goes up at the next sync.
- ⚡ **Flashes from your browser.** One click installs it and sets up your Wi-Fi. No tools to install.
- 📱 **Set up from your phone.** A built-in web page handles settings, meter pairing, status and logs.
- 🕒 **Checks the meter's clock.** It compares the meter's clock with internet time on every sync and corrects reading times if the meter is off, including a missed daylight-saving change.
- 🔔 **Tells you when the clock drifts.** It can send an alert to a webhook (for example n8n → Discord), and another when the clock is back in sync.
- 🍽️ **Keeps meal markers.** Before meal, after meal, fasting and bedtime tags go into the Nightscout notes.
- 🧪 **Skips control-solution tests.** They never reach Nightscout.

## 🧭 How it works

```mermaid
flowchart LR
    M["🩸 <b>Contour Next One</b><br/><small>glucose meter</small>"]
    B["📟 <b>Contour Bridge</b><br/><small>ESP32-C3 · contour-bridge.local</small>"]
    N["📈 <b>Nightscout</b><br/><small>BG Check treatment</small>"]
    P["📱 <b>Your phone</b><br/><small>settings · pairing PIN</small>"]

    M -- "Bluetooth LE<br/>Glucose Profile" --> B
    B -- "Wi-Fi · HTTPS" --> N
    P -. "web page" .-> B
```

1. **You take a reading.** The meter wakes up and advertises over Bluetooth for a short time.
2. **The bridge connects.** It uses the pairing made with the meter's PIN the first time, and reads the meter's clock.
3. **It asks for new readings only.** It uses the standard Bluetooth *Record Access Control Point* to request everything after the last reading it uploaded.
4. **It uploads them to Nightscout** in batches. To make room for the secure connection, it briefly switches Bluetooth off, then turns it back on.

## ✅ Supported devices

| Glucose meter | Status |
|---|---|
| **Ascensia Contour Next One** | ✅ Tested |
| Other Contour meters with Bluetooth | 🟡 Untested. Should work if they use the standard Bluetooth Glucose Profile |
| Other brands using the standard Bluetooth Glucose Profile (service `0x1808`) | 🟡 Untested. Might work: pairing and reading requests are standard |
| Meters with their own Bluetooth protocol | ❌ Won't work |

| Bridge board | Status |
|---|---|
| **ESP32-C3 SuperMini** | ✅ Tested |
| Other ESP32-C3 boards (e.g. ESP32-C3-DevKitM-1) | 🟡 Untested. Same firmware; the status LED may be on a different pin (GPIO8 here) |
| ESP32, ESP32-S3 and other chips | ❌ Not built for them yet |

| Everything else | Status |
|---|---|
| Nightscout (cgm-remote-monitor), v1 API, with an access token | ✅ Tested (including behind Cloudflare) |
| Web flasher in **Chrome** or **Edge** on desktop | ✅ Tested |
| Web flasher in Firefox or Safari | ❌ No Web Serial support. Use Chrome or Edge, or Option 2 |

> Got it working with another meter or board? Open an issue and it'll go in the table.

## 🧰 What you need

| Part | Notes |
|---|---|
| **ESP32-C3 SuperMini** | A few dollars online. Anything that says "ESP32-C3 Super Mini" with a USB-C port. |
| **USB-C cable + any USB power adapter** | A **data** cable for flashing. After that, any phone charger will run it. |
| **A case** *(optional)* | See below. |

### 🖨️ Case

The bridge lives in the **[ESP32-C3 SuperMini Case | Options](https://makerworld.com/en/models/1072508-esp32-c3-supermini-case-options)** by **[i-BoxIt](https://makerworld.com/en/@i.boxit)** on MakerWorld. Thanks to i-BoxIt for a great little design! 🙏

Used here: the **button + LED top** with the **minimal bottom (no holes)**. Download it from MakerWorld, and see the model page for its licence.

## 🚀 Get started

### Option 1: Flash from your browser (recommended)

<a href="https://liyafixes.dev/contour-nightscout-bridge/"><img src="docs/flash-button.svg" alt="Flash from your browser" width="300"></a>

1. Plug the ESP32-C3 into your computer with a **data** USB-C cable. Some cables only charge.
2. Open the **[web flasher](https://liyafixes.dev/contour-nightscout-bridge/)** in Chrome or Edge and click **Install**.
3. Pick the board's serial port (it shows up as *USB JTAG/serial debug unit*) and let it flash. It takes about a minute.
4. **Enter your Wi-Fi** when it asks. The flasher sends the network and password straight to the bridge over USB using [Improv](https://www.improv-wifi.com/). The bridge only saves them if it connects.
5. Click **Visit device** to open the bridge's page, then go on to [Set up](#set-up).

> **Updating later?** Use the same button. Untick **Erase device** to keep your Wi-Fi, Nightscout settings and meter pairing.

### Option 2: Flash it yourself

For tinkerers, or if you'd rather build from source. You'll need [PlatformIO](https://platformio.org/).

```bash
git clone https://github.com/pandaboy6621/contour-nightscout-bridge.git
cd contour-nightscout-bridge
pio run -t upload -t monitor
```

If the upload won't start, hold **BOOT**, tap **RESET**, release BOOT, and try again.

Then connect it to Wi-Fi in one of two ways:

- **📶 Setup hotspot:** with no Wi-Fi saved, the bridge opens an open hotspot called **`contour-bridge-setup`**. Join it from your phone and the setup page should pop up. If it doesn't, go to **http://192.168.4.1**. The hotspot also comes back if the bridge can't reach your Wi-Fi for 30 seconds.
- **🔌 Improv over USB:** use the web flasher's button on an already-flashed board, or any other Improv client.

<a id="set-up"></a>

## ⚙️ Set up

Open **http://contour-bridge.local**. On some Android phones `.local` names don't work, so use the IP address from your router instead.

1. **Settings tab**
   - **Nightscout URL** and **access token**. See [the token section](#token) for what the token needs. Tap **Test connection** to check them.
   - **Meter clock timezone:** the zone the meter's clock is set to. The meter stores local time with no zone, so this is needed to get the times right.
   - **Ignore readings older than:** on the first sync, how far back to upload. `48` hours is a good start; `0` uploads the meter's whole history.
2. **Meter tab:** put the meter in Bluetooth pairing mode, tap **Scan for meters** and pick yours.
3. **Enter the PIN** shown on the meter in the box that appears at the top of the page, **within about 30 seconds**. It says *Paired successfully* when it works.
4. **Take a reading.** 🎉 It should show up in Nightscout within a few seconds.

### 🔔 Optional: clock-drift alerts

The Contour Next One's clock can't be set over Bluetooth, and it doesn't change for daylight saving. So the bridge can tell you when the meter's clock is off.

1. Make a webhook that forwards a message somewhere you'll see it. In **n8n**, that's **Webhook** (POST) → **Discord** (or Telegram, email, …).
2. In the bridge's **Settings → Alerts**, paste the webhook URL and choose a threshold (default **10 minutes**). Tap **Send test alert**.

The bridge POSTs JSON like this:

```json
{ "source": "contour-bridge", "event": "meter_clock_drift", "offset_minutes": 66,
  "message": "The meter's clock is 66 min fast (meter says 12:31, actual time 11:25), probably a missed daylight-saving change. ..." }
```

`event` is `meter_clock_drift`, `meter_clock_ok` once it's fixed, or `test`. It only alerts again if the drift changes by 5 minutes or more, so a meter that stays an hour off won't message you on every reading.

<a id="token"></a>

## 🔑 Nightscout access token

Use an access token instead of your `API_SECRET`. The secret gives full admin access to your site.

> [!IMPORTANT]
> The built-in **`careportal`** role is **not enough**. Nightscout checks *read* permission on every request to a collection, uploads included, so a create-only token gets `401 Unauthorized`.

1. In Nightscout **Admin Tools → Add new Role**, name it `bg-uploader` and give it:
   ```
   api:treatments:read, api:treatments:create
   ```
   Also add `api:entries:read, api:entries:create` if you turn on *Upload as mbg entry*.
2. **Add new Subject**, name it `contourbridge`, with the role `bg-uploader`.
3. Copy its token (it looks like `contourbridge-1a2b3c4d5e6f7a8b`) into the bridge's **Settings** tab.

**Test connection** may still show `canRead: false` and `canWrite: false`. That's expected: those flags check for access to *everything*, not just treatments.

## 🛟 Troubleshooting

| Symptom | Fix |
|---|---|
| Uploads fail with **HTTP 401** | The token's role is missing `api:treatments:read`. See [the token section](#token). |
| The PIN box disappears before you can type | You have about 30 s from when the meter shows the PIN. Put the meter in pairing mode again and have the page open first. |
| **Not paired** after the meter was paired with the Contour app | The meter only stays paired with one device. Pair it with the bridge again from the Meter tab. |
| `contour-bridge.local` doesn't open | Use the IP address from your router, and set a DHCP reservation so it doesn't change. |
| Readings show up an hour off | The meter's clock is wrong, often a missed daylight-saving change. Fix it in the meter's settings. The bridge corrects new uploads in the meantime. |
| The web flasher can't find the board | Use Chrome or Edge and a data cable. Hold **BOOT** while plugging in to force download mode. |

<details>
<summary><b>💡 Status LED</b></summary>

| Pattern | Meaning |
|---|---|
| Fast blink | Waiting for the pairing PIN |
| Slow blink (1 s) | Setup hotspot is on |
| Solid | Wi-Fi not connected |
| Short blip every 3 s | All good |

</details>

<details>
<summary><b>⌨️ Serial console (115200 baud)</b></summary>

| Type | What it does |
|---|---|
| `123456` | Enter the pairing PIN while the meter is pairing |
| `forget` | Clear the meter pairing and the record position |
| `reset` | Erase all settings and restart |

The serial port also speaks Improv, so Improv tools can set up Wi-Fi over the same cable.

</details>

<details>
<summary><b>🛠️ For developers</b></summary>

- **Build:** PlatformIO, pinned to the [pioarduino](https://github.com/pioarduino/platform-espressif32) ESP32 platform (Arduino core 3.3.11). Pinning it makes local and CI builds identical and produces `firmware.factory.bin` for the web flasher.
- **CI:** `.github/workflows/firmware.yml` builds every push and publishes `web/` (installer page, manifest and firmware) to GitHub Pages. Tagged `v*` releases get the binary attached.
- **Put the flash button on your own site:** paste [`web/embed-snippet.html`](web/embed-snippet.html) into the page. The site needs HTTPS for Web Serial.
- **Bluetooth details:** Glucose service `0x1808`. The bridge subscribes to Measurement `2A18`, Context `2A34` and RACP `2A52`, and reads Current Time `2A2B` for the clock check. Bonding uses passkey entry, with the bridge as a keyboard-only device.
- **Memory:** Arduino's mbedTLS reserves fixed 16 KB in and out buffers. That doesn't fit next to the Bluetooth stack on a C3, so uploads run with Bluetooth briefly shut down. Bonds live in flash and survive it.

</details>

## ⚠️ Notes and limitations

- **One paired device at a time.** Pairing the meter with the bridge can break the Contour Diabetes app's pairing, and the other way round.
- **The bridge's page has no login.** Anyone on your network, or on the setup hotspot while it's up, can change its settings. Saved passwords and tokens are never sent back to the page.
- **Nightscout's certificate isn't checked.** The connection is encrypted, but the bridge doesn't verify who it's talking to.
- **The meter's clock can't be set over Bluetooth.** On the Contour Next One the time setting is read-only, so the bridge corrects reading times instead.
- Uploads are always in mg/dL. Nightscout shows them in whatever units you've set.

> [!CAUTION]
> This is a hobby project, **not a medical device**. Don't make treatment decisions based on whether a reading did or didn't reach Nightscout. Always check your meter.
