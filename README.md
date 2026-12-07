<div align="center">

# 🧪 Connected Bioreactor

**Heating · Stirring · pH, controlled on a Nano ESP32 and monitored live from the browser**

ENGF0001 Challenge 2 · Team 8

![Nano ESP32](https://img.shields.io/badge/controller-Nano%20ESP32-00979D?logo=arduino&logoColor=white)
![MQTT](https://img.shields.io/badge/link-MQTT-660066?logo=mqtt&logoColor=white)
![Node.js](https://img.shields.io/badge/server-Node.js%20%E2%89%A5%2022.5-339933?logo=nodedotjs&logoColor=white)
![SQLite](https://img.shields.io/badge/store-SQLite-003B57?logo=sqlite&logoColor=white)
![React](https://img.shields.io/badge/dashboard-React%20%2B%20Vite-61DAFB?logo=react&logoColor=black)

[Quick start](#-quick-start) ·
[Architecture](#-architecture) ·
[Data format](#-data-format) ·
[Firmware & wiring](#-firmware--wiring) ·
[API](#-rest-api)

<br>

<img src="docs/images/dashboard.png" alt="Live dashboard: temperature, pH and stirring speed cards with spec bars, a trend chart with the set point and tolerance band, the data log, set point sliders and actuator switches" width="900">

<sub>The dashboard in simulation mode (<code>npm run dev</code>, no hardware needed).</sub>

</div>

<!--
  Rig photos: drop them in docs/images/ and uncomment this block.

<p align="center">
  <img src="docs/images/rig.jpg" alt="The bioreactor rig on the bench" width="440">
  <img src="docs/images/electronics.jpg" alt="Nano ESP32, DevKitC and driver boards" width="440">
</p>
-->

---

## ✨ What it does

<table>
<tr>
<td width="33%" valign="top">

### 🌡️ Heating
Calibrated NTC thermistor, **PID** on a 30 W heater.
Duty hard-capped at **60 %**, over-temperature trip at 40 °C, sensor-fault cut-out.

**25 – 35 °C** · ± 0.5 °C

</td>
<td width="33%" valign="top">

### 🌀 Stirring
Hall sensor (70 pulses / rev) and a **PI** loop on RPM every 10 ms.
PWM ramp limit and a stall alarm that stops the motor.

**500 – 1500 RPM** · ± 20 RPM

</td>
<td width="33%" valign="top">

### ⚗️ pH
Two-segment probe calibration and a **dose / mix** state machine with a ± 0.1 dead band, driving acid and alkali peristaltic pumps.

**pH 3 – 7** · default 5

</td>
</tr>
</table>

Every sample is stored in **SQLite**, shown live on a **React dashboard**, and
checked by the **Data Analysis** fault detector ([analysis/](analysis/README.md)).
Set points go back down to the Nano, which range-checks them and confirms each one.

---

## 🧩 Architecture

Two ESP32 boards split the work, as the *Connectivity* specification asks: the
**Nano ESP32** runs the control loops next to the hardware, and the
**ESP32 DevKitC** bridges it to the network over Wi-Fi and MQTT.

```mermaid
flowchart LR
    subgraph RIG["🔧 Bioreactor rig"]
        S["Sensors<br/>thermistor · pH probe · Hall"]
        A["Actuators<br/>heater · pumps · stirrer"]
        N["<b>Nano ESP32</b><br/>control loops"]
        S --> N --> A
    end
    T["TTGO T-Display<br/>offline monitor"]
    B["<b>DevKitC</b><br/>UART ↔ Wi-Fi / MQTT"]
    M(["MQTT broker<br/>engf0001.cs.ucl.ac.uk"])
    SV["<b>Node.js server</b><br/>Express + SQLite"]
    UI["<b>React dashboard</b>"]
    DA["Data Analysis<br/>fault detector"]

    N <-->|"UART · JSON lines"| B
    N -.->|tap| T
    B <-->|"telemetry / commands / ack"| M
    M <--> SV
    SV <-->|REST| UI
    M -->|telemetry| DA
    DA -->|alerts| M
```

| Path | What lives there |
| --- | --- |
| [`firmware/nano_controller/`](firmware/nano_controller/) | Nano ESP32: sensors, actuators, control loops, UART (the merged controller) |
| [`firmware/devkit_bridge/`](firmware/devkit_bridge/) | DevKitC: UART ↔ Wi-Fi/MQTT bridge with NTP timestamps and offline buffer |
| [`firmware/ttgo_t_display/`](firmware/ttgo_t_display/) | TTGO T-Display offline monitor (taps the UART, no Wi-Fi) |
| [`firmware/heating/`](firmware/heating/) · [`stirring/`](firmware/stirring/) | Subsystem bench sketches, merged into the controller |
| [`firmware/esp32_bioreactor/`](firmware/esp32_bioreactor/) | Single-board HTTP fallback (no MQTT) |
| [`backend/`](backend/) | Express API (`server.js`), SQLite layer (`db.js`), MQTT bridge (`mqtt.js`), demo seeder and simulator |
| [`frontend/`](frontend/) | React + TypeScript + Vite dashboard |
| [`analysis/`](analysis/) | Robust z-score fault detector, scoring and live alerts |
| [`scripts/`](scripts/) · [`tools/`](tools/) | Dev runner, MQTT monitor, team message board |

---

## 🚀 Quick start

Needs **Node.js ≥ 22.5** (the backend uses the built-in `node:sqlite`).

```bash
npm install                    # backend
npm --prefix frontend install  # dashboard
npm run dev                    # API on :3001, dashboard on :5173
```

Open <http://localhost:5173>. The server starts in **simulation mode**, so the
dashboard is live without any hardware. Point the bridge at the same broker
(or set `SIMULATE=false`) to see the real rig.

<details>
<summary><b>Single server, configuration and database reset</b></summary>

<br>

```bash
npm run build   # builds frontend/dist
npm start       # API + dashboard on http://localhost:3001
```

| Variable | Default | Description |
| --- | --- | --- |
| `PORT` | `3001` | HTTP port |
| `DB_PATH` | `backend/bioreactor.db` | SQLite file location |
| `SIMULATE` | `true` | `false` turns off the live simulator |
| `SEED` | `true` | Seed demo history when the database is empty |
| `MQTT_URL` | *(unset)* | Broker. The team uses `mqtt://engf0001.cs.ucl.ac.uk:1883` (UCL network or VPN) |
| `MQTT_TOPIC` | `bioreactor` | Topic prefix |
| `MQTT_DEVICE_ID` | `bio1` | Device id for outgoing commands |

Put them in `.env` (gitignored) or on the command line:

```bash
PORT=3001 SIMULATE=false npm start
```

```bash
npm run reset-db   # deletes the .db file; it is recreated and re-seeded on next start
npm run monitor    # prints every message on bioreactor/bio1/# with a timestamp
```

</details>

---

## 📡 Data format

> [!IMPORTANT]
> Telemetry, commands, ack and status follow this JSON. Changes are agreed by
> the team first (see [AGENTS.md](AGENTS.md)), and the server keeps accepting
> the old flat format until everyone has switched.

### MQTT topics

`<device>` is `bio1` by default and must match on both sides (`MQTT_DEVICE_ID`
on the server, `DEVICE_ID` in the firmware).

| | Topic | Publisher → subscriber |
| --- | --- | --- |
| ⬆️ Uplink | `bioreactor/<device>/telemetry` | DevKitC → server, Data Analysis |
| ⬇️ Downlink | `bioreactor/<device>/commands` | server → DevKitC |
| ✅ Ack | `bioreactor/<device>/ack` | DevKitC → server |
| 🟢 Status | `bioreactor/<device>/status` | DevKitC → server (`online` / `offline`, retained) |
| ⚠️ Alerts | `bioreactor/<device>/alerts` | Data Analysis → server, shown in the Activity feed |

### ⬆️ Uplink: sensors → SQLite → dashboard

1. The Nano samples the thermistor, pH probe and Hall sensor at **10 Hz** and runs the control loops.
2. Every second it sends one JSON line on `Serial1` with the mean / min / max of the window.
3. The DevKitC reads it on `Serial2`, swaps the Nano's boot-relative `window` times for **unix seconds from NTP**, adds `ts` (window end, unix ms) and publishes to `…/telemetry`.
4. The server, subscribed to `bioreactor/+/telemetry`, stores a row in SQLite. The means feed the dashboard; the full JSON is kept in a `raw` column for Data Analysis.
5. The dashboard polls `GET /api/status` and `/api/readings`.

<details>
<summary><b>Telemetry JSON</b></summary>

<br>

```json
{
  "device": "bio1", "seq": 42,
  "window": {"start": 1763300000.0, "end": 1763300001.0, "seconds": 1.0, "samples": 10},
  "ts": 1763300001000,
  "temperature_C": {"mean": 29.51, "min": 29.42, "max": 29.60},
  "pH":            {"mean": 5.08,  "min": 5.05,  "max": 5.11},
  "rpm":           {"mean": 1002,  "min": 996,   "max": 1008},
  "actuators_avg": {"heater_pwm": 0.60, "motor_pwm": 0.70, "acid_pwm": 0.0, "base_pwm": 0.0},
  "setpoints": {"temperature_C": 30.0, "pH": 5.0, "rpm": 1000},
  "mode": "auto", "sp_source": "dashboard", "alarms": []
}
```

- On the Nano, `window.start` / `window.end` are milliseconds since boot and there is no `ts`; the DevKitC adds both.
- `sp_source` is `default` (boot values), `dashboard` or `potentiometer`. The potentiometer on A2 sets the **temperature** set point (25–35 °C). The last one moved wins: turning the knob by 0.5 °C takes over, and the next dashboard command with a temperature takes it back. With no network, no command can arrive, so the knob stays in charge.
- `alarms` is empty when all is well. The Nano can send `temp_sensor_fault`, `over_temp` (40 °C trip), `heater_pwm_fault`, `stall`, `ph_probe_fault` and `ph_dose_limit` (a pump reached its total-ml cap, so auto dosing stopped).
- If no valid temperature sample arrived in a window, `temperature_C` mean / min / max are `null`.

</details>

### ⬇️ Downlink: dashboard → Nano → ack

1. The operator changes a set point or toggles an actuator.
2. The server publishes the command to `…/commands` with an `id`.
3. The DevKitC forwards the raw JSON over UART.
4. The Nano **range-checks** every value (25–35 °C, pH 3–7, 500–1500 RPM, mode `auto` / `manual`). All valid: it applies them. Any out of range: it applies none.
5. It replies with what it is now using; the DevKitC publishes that to `…/ack`. The dashboard shows *confirmed*, or a warning if the command was rejected or no ack came within 5 s.

<details>
<summary><b>Command and ack JSON</b></summary>

<br>

```json
{"id": "…uuid…", "type": "setpoints",
 "payload": {"temperature_C": 32.0, "pH": 5.5, "rpm": 1150, "mode": "auto"}}
```

```json
{"id": "…uuid…", "ok": true, "applied": {"temperature_C": 32.0, "pH": 5.5, "rpm": 1150}}
```

The server marks the command confirmed or rejected and resyncs its set points to `applied`.

</details>

### 🛟 Presence and link-drop buffering

The bridge's MQTT **last will** is `"offline"` (retained) on `…/status`, and it
publishes `"online"` as soon as it connects, so the dashboard shows *Device
offline* even after a power cut. While disconnected it buffers up to **120
samples (~2 min)** and flushes them on reconnect with their original `seq`, so
no sample is lost.

---

## 🔌 Firmware & wiring

> [!CAUTION]
> **Heater safety.** The heater duty is capped at **60 % (153/255)** in the Nano
> firmware. Never raise or bypass it. It may only be lowered after measuring the
> battery voltage and heater resistance (max duty = 30 × R / V²). The ~4 A heater
> current never runs through the breadboard rails.

> [!WARNING]
> **Credentials.** Wi-Fi and eduroam credentials live only in a gitignored
> `secret.h` in each firmware folder. Copy `secret.h.example` to `secret.h` and
> fill in your own; broker settings go in `.env`. Never commit either.

**Arduino IDE setup:** board package *esp32 by Espressif Systems* **3.x**, libraries
**ArduinoJson 7** and **PicoMQTT** (bridge).

### Nano ESP32 pin map

| Signal | Pin | Hardware |
| --- | --- | --- |
| 🌡️ Thermistor divider | `A0` | 10 kΩ NTC + 10 kΩ series resistor |
| ⚗️ pH probe board | `A1` | analog conditioning output |
| 🎛️ Potentiometer | `A2` | local set point input |
| 🌀 Hall sensor | `D2` | 70 pulses / revolution |
| 🔥 Heater | `D3` | 3 Ω, 30 W element (PWM) |
| 🟥 Acid pump | `D4` | 6 V peristaltic pump |
| 🟦 Alkali pump | `D5` | 6 V peristaltic pump |
| ⚙️ Stirrer | `D6` | motor driver PWM |

### UART link: Nano ↔ DevKitC

Crossed, **115200 baud**, line-delimited JSON, common ground.

| Nano ESP32 | DevKitC (WROVER) | Wire |
| --- | --- | --- |
| TX1 `D1` | RX2 `GPIO4` | grey |
| RX0 `D0` | TX2 `GPIO25` | purple |
| `GND` | `GND` | red |

> [!NOTE]
> Our DevKitC is an ESP32-WROVER, where GPIO16/17 belong to the PSRAM, so the
> bridge uses GPIO4/25. Both sides must pass the pins to `begin()` explicitly:
> the esp32 3.x core's defaults are not the pins we wired.

### 📺 LilyGO T-Display (offline monitor)

The TTGO T-Display shows the live readings with no laptop, Wi-Fi or server. It
only **listens** on the UART link above (it never transmits), so it cannot
disturb the Nano or the bridge. It needs no Nano pin of its own.

| T-Display | Connects to | Line | Needed |
| --- | --- | --- | --- |
| `GND` | Nano `GND` | common ground | yes |
| `GPIO27` | Nano TX1 `D1` (same wire as DevKitC `GPIO4`) | telemetry | yes |
| `GPIO21` | DevKitC TX2 `GPIO25` (same wire as Nano `D0`) | commands | optional |

**What it shows** (landscape, 240 × 135):

| Area | Content |
| --- | --- |
| Header | Mode chip (`AUTO` / `MANUAL`), set point source (`DASH` / `KNOB` / `BOOT`), and `LIVE` (green) or `NO DATA 12s` (red, seconds since the last telemetry) |
| Three cards | **TEMP** (°C, 1 dp), **pH** (2 dp), **RPM**: the 1 s mean with `SP …` underneath. Green within tolerance of the set point (±0.5 °C, ±0.1 pH, ±20 RPM), amber outside, grey when the data is old |
| No value | `--` when the mean is `null` (thermistor or pH probe fault) |
| Four pills | `HEAT`, `ACID`, `BASE`, `STIR`: lit when that output ran in the last 1 s window |
| Alarm bar | `ALL OK`, or the Nano's alarms in red, most serious first, one every 2 s when there are several |

Colours match the web dashboard, and each frame is drawn off-screen and pushed
whole, so nothing flickers. Set points come from the telemetry and from the
Nano's acks; the optional commands tap shows a change as soon as the dashboard
sends it. Build with `esp32 by Espressif` 3.x, **TFT_eSPI** (TTGO T-Display
pinout, see the sketch header) and **ArduinoJson 7**.

### Bridge settings

Set `WIFI_SSID`, `WIFI_PASS`, `MQTT_BROKER`, `DEVICE_ID` and `TOPIC` in
`firmware/devkit_bridge/`. The course broker `engf0001.cs.ucl.ac.uk` is reachable
on the UCL network, eduroam or VPN. Off campus, `broker.hivemq.com` works for
testing, but anyone can read and publish on it.

<details>
<summary><b>Single-board HTTP fallback</b></summary>

<br>

`firmware/esp32_bioreactor/esp32_bioreactor.ino` does everything on one ESP32 and
talks straight to the server: it `POST`s the same telemetry JSON to `/api/ingest`
and reads commands from the response or `/api/commands/pending`. Set `SERVER` to
your computer's LAN IP (`http://192.168.1.50:3001`, **not** `localhost`).

</details>

---

## 🧭 REST API

<details>
<summary><b>Endpoints</b></summary>

<br>

| Method | Endpoint | Description |
| --- | --- | --- |
| `GET` | `/api/status` | Latest reading, set points, actuator states, device online status |
| `GET` | `/api/readings?param=temp\|ph\|rpm&range=10m&points=140` | Time series for charts |
| `GET` | `/api/log?limit=100` | Most recent readings |
| `GET` | `/api/events?limit=40` | Activity feed |
| `POST` | `/api/setpoints` | `{ temp?, ph?, rpm?, mode? }`, clamped to spec |
| `POST` | `/api/control` | `{ heater?, pump_acid?, pump_alkali?, stirrer? }` |
| `POST` | `/api/ingest` | HTTP fallback: device pushes a reading; response carries pending commands |
| `GET` | `/api/commands/pending` | Device polls pending commands |
| `POST` | `/api/commands/ack` | `{ ids: [...] }` acknowledges commands |
| `GET` | `/api/health` | Liveness check |

</details>

<details>
<summary><b>SQLite schema</b></summary>

<br>

| Table | Contents |
| --- | --- |
| `readings` | One row per sample: `ts`, `temperature`, `ph`, `rpm`, actuator flags, full `raw` JSON |
| `settings` | Single row: operator set points and mode (`auto` / `manual`) |
| `control_state` | Single row: actuator states |
| `commands` | Outbound command queue for two-way communication |
| `events` | Human-readable activity log |

</details>

---

## 📊 Data Analysis

A robust z-score detector (median + MAD baseline, hysteresis alerts) watches the
telemetry and publishes alerts that appear in the dashboard's Activity feed.
Training, scoring and the live scoreboard are in [analysis/README.md](analysis/README.md).

<p align="center">
  <img src="analysis/data/three_faults_20261125_091936_plot.png" alt="Detector run on the three_faults stream: signals with true faults shaded red and alerts shaded blue" width="640">
  <br>
  <sub>Detector on the simulator's <code>three_faults</code> stream: true faults in red, alerts in blue.</sub>
</p>

---

<div align="center">
<sub>ENGF0001 Engineering Challenges · UCL · 2026</sub>
</div>
