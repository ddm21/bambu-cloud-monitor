# Bambu Cloud Monitor

Remote Bambu Lab 3D printer monitor powered by a **headless ESP32 MQTT bridge** and a **zero-secret Cloudflare-hosted HTML + JavaScript + Tailwind CSS dashboard** connected through **BunkerM**.

Reference telemetry & UI design come from `esp32-wireless-timelapse-capture/sketches/bambu_monitor/bambu_monitor.ino`.

## Architecture

```text
Bambu Printer (LAN MQTTS :8883)
        │  device/<SERIAL>/report
        ▼
ESP32 Bridge (firmware/bambu_mqtt_bridge/)
        │  <PREFIX>/<SERIAL>/status        (retained JSON)
        │  <PREFIX>/<SERIAL>/availability  (LWT: online / offline)
        ▲  <PREFIX>/<SERIAL>/cmd           ("refresh" → pushall)
        ▼
BunkerM MQTT Broker (TCP :1900 / WSS :8083)
        │  MQTT.js over WSS
        ▼
Cloudflare Worker + Static Assets (web/)
  • Pure static UI — zero secrets or serial numbers stored in Cloudflare
  • Each browser prompts for Broker URL, Serial, Username & Password (localStorage)
```

## 1. Configure `.env` (for ESP32 Bridge)

```powershell
Copy-Item .env.example .env
# Edit .env with your Wi-Fi, Bambu printer, and BunkerM details
powershell -ExecutionPolicy Bypass -File .\scripts\sync-env.ps1
```

`sync-env.ps1` generates (both gitignored):
- `firmware/bambu_mqtt_bridge/secrets.h`
- `web/.dev.vars`

## 2. BunkerM WebSockets & ACL Setup

1. Ensure Mosquitto inside BunkerM has a WebSocket listener in `/etc/mosquitto/mosquitto.conf` (and restart the `mosquitto` process):
   ```text
   listener 8083
   protocol websockets
   ```
2. Expose port `8083` over HTTPS (e.g. Easypanel Domain → container port `8083`) so browsers can connect via `wss://`.
3. Create two clients in BunkerM (**ESP32** and **Web Dashboard**) and optionally lock them down with Roles/ACLs:
   - **ESP32 (`esp-publish`):** `Publish (Client Send)` on `bambu/+/status` & `bambu/+/availability`; `Subscribe (Pattern)` on `bambu/+/cmd`.
   - **Web (`web-dashboard`):** `Subscribe (Pattern)` on `bambu/+/status` & `bambu/+/availability`; `Publish (Client Send)` on `bambu/+/cmd`.

## 3. Compile & Flash Firmware

**ESP32-C3 SuperMini:**
```powershell
arduino-cli compile --upload -p COM3 --fqbn esp32:esp32:esp32c3:PartitionScheme=huge_app,CDCOnBoot=cdc firmware/bambu_mqtt_bridge
```

**ESP32-S3:**
```powershell
arduino-cli compile --upload -p COMx --fqbn esp32:esp32:esp32s3:CDCOnBoot=cdc,PartitionScheme=huge_app firmware/bambu_mqtt_bridge
```

## 4. Deploy Web Dashboard (Cloudflare Workers)

```powershell
cd web
npx wrangler deploy
```

No Wrangler secrets are required — every user enters their BunkerM `wss://` URL, printer serial number, username, and password in the browser modal (saved only in that device's `localStorage`).
