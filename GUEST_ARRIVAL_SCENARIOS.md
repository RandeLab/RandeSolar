# RandeLab Guest Arrival Scenarios — Thought Experiment & UX Audit

- **Date:** 2026-12-22
- **System Baseline:** Firmware **`v2.7.10-p0-autoreturn`** • Dashboard **`v4.14`** • Mini Display **`v2.5`**
- **Hardware:** M5Stack StamPLC (`192.168.1.100`), Victron MPPT 75|15 (`Load Output = Always on`), 4× VOLTIC 95 Ah (380 Ah @ 12 V), RDDSPON 6000 W Inverter, 1-0-2 changeover switch (`1: Inverter` / `0: OFF` / `2: Generator`), 12 V Wi-Fi + TRB500 5G PoE on **Relay 3 NC** (~2.5–3.7 W).
- **Related Docs:** [AUTARKIE_AND_THRESHOLDS.md](./AUTARKIE_AND_THRESHOLDS.md) • [docs/stamplc_display_manual.md](./docs/stamplc_display_manual.md) • [README.md](./README.md)

---

## Printable Wall Card ("30-Second Arrival / Departure")

> **ARRIVING AT RANDELAB**
> 1. Look at the small screen (**Page 0**). If you see the glowing **🌲 Pine Tree**, press **`[C]` (right button)** **once**.
> 2. The **🥥 Coconut** appears → 230 V power turns **ON** immediately, Wi-Fi/5G wakes up in **~45–60 seconds**.
> 3. Confirm the big rotary switch is on **`1` (Inverter)** for 230 V sockets.
>
> **LEAVING RANDELAB**
> 1. On the **🥥 Coconut** screen, press **`[C]` (right button)** **once**.
> 2. The **🌲 Pine Tree** appears → 230 V Inverter turns **OFF**, Autarkie 2.0 protects the battery automatically.
> 3. *(Don't wait for the 60 s screen timeout — you're done!)*

---

## Character 1 — *Nora* (The Woman • Non-Technical Artist-in-Residence)

**Profile:** Painter and sound artist arriving alone for a quiet winter weekend. Zero interest in voltages, relays, or Telegram bots — she just wants lights, a kettle, Wi-Fi, and warmth.

**Conditions on Arrival:** Friday 18:30, dark & foggy (`2 °C` outside). The cabin has been empty for 10 days; battery is at **`11.92 V`** (`ECO 5m/1h`). On the StamPLC screen she sees a **glowing yellow Alpine Pine tree + Crescent Moon**, a **red `NET` dot**, and the left temperature bar sitting near the bottom (`6 °C`).

### Her Journey Step-by-Step
1. **Walks in & spots the screen:** She sees **`[A] Menu` | `[B] Next >` | `[C]AUTO:ON`**. She reads the little wall card: *"See a pine tree? Press `[C]` once."*
2. **Presses `[C]` once:**
   - Crisp high beep (`1800 Hz`).
   - Pine tree vanishes → **Hackteria Neon Coconut** appears!
   - Banner flashes **`HOME: INV ON`**.
   - **Relay 1** clicks ON (230 V Inverter live), **Relay 3** closes (12 V Wi-Fi + 5G PoE starts booting), `autarky_mode = false` saved to NVS.
3. **Waits for Wi-Fi (the tricky minute):** For ~45–60 seconds, her phone doesn't see `RandeLab` Wi-Fi yet while the TRB500 boots 5G. *(She briefly wonders if it worked — but the `NET` dot on the right is already **cyan**, and the house icon says `MAN`.)*
4. **Tests a 230 V wall socket:** Plugs in her lamp. Lights turn on immediately! *(Had the big 1-0-2 switch been on `0`, she'd have no 230 V despite the Coconut — hence the sticker recommendation below.)*
5. **Checks room temperature:** After lighting the wood stove, she watches the left-hand **8-pixel RandeChistli VU bar** climb from blue (`6 °C`) through green (`18 °C`) to warm amber (`21 °C`) without touching a single button.
6. **Curiously taps `[B]`:** Sees Watts & Volts (`P1/5`), gets confused by `dBm` and `RSRP` on `P3/5`, walks away — **60 seconds later**, the display calmly returns to her Neon Coconut on its own.
7. **Cloudy Saturday morning:** Even though battery dips briefly under `12.00 V` while boiling water for tea, her **15-minute `< 11.80 V` debounce** keeps the kettle running AND `MANUAL` mode keeps her Wi-Fi permanently ON.
8. **Sunday departure:** Reads the card, presses **`[C]`** once on the Coconut → low tone (`1000 Hz`), **Pine Tree** returns, Inverter clicks OFF, `AUTARKIE ON` flashes, local presence hold clears. Done in 2 seconds!

### UX Friction Points Found for Nora
- **Wait-time confusion (~45–60 s Wi-Fi boot):** Needs one line on the wall card: *"Wi-Fi takes ~1 min to wake — don't press `[C]` a second time!"*
- **Big 1-0-2 rotary switch state:** If left on `0` (OFF) or `2` (Generator), pressing `[C]` turns on the inverter with no power reaching the sockets. Needs a green sticker on **`1`**.
- **LED Strip (Relay 2):** Once wired on Relay 2, Nora won't look inside `[A] Menu` to find a light switch unless labeled or kept on a normal wall switch.

---

## Character 2 — *Lukas* (The Man • High-Tech Embedded Maker)

**Profile:** Firmware engineer visiting to build a workshop shelf with a circular saw and run RF tests on the TRB500. Reads schematics for fun and immediately opens the web dashboard on the train.

### His Journey Step-by-Step
1. **On the train (1 hour before arrival):**
   - Opens https://randelab.github.io/RandeSolar/ and checks **Plot 5** (*Autarkie 2.0 Status & 12V-Netz (R3) Verlauf*) — confirms the cabin spent the night in `ECO (5m/1h)` and hit `ECO_SOLAR` at 09:30 with `12.48 V`.
   - Sends **`/autarky off`** to **`@RandeSolarBot`**. Even if the cabin were sleeping in a 55-minute Eco gap, Telegram queues it server-side and wakes RandeLab into permanent `MANUAL` 24/7 mode before he arrives.
   - *(Checks `/inverter`: understands that remote `/autarky off` intentionally does **not** auto-start the 6000 W inverter unattended for fire/heater safety.)*
2. **Walks into the cabin:**
   - Sees the **Neon Coconut** + grey `MAN` house + cyan `NET` dot (his `/autarky off` already ran!).
   - Opens **`[A] Menu`** on Page 0 (or clicks `R1 • INV` on [mini.html](./mini.html)) and turns **Inverter (R1) ON**.
   - Browses Pages `1–5` with `[B]` to verify BLE RSSI (`-63 dBm`), `Buf: 0rec`, TRB500 `5G-NSA`, MeteoSwiss irradiance, and Dallas 1-Wire ID (`temp_dallas1`). Walks away → LCD returns to Page 0 after 60 s.
3. **Runs heavy power tools (circular saw + vacuum):**
   - Startup surges sag the 12 V bank to `11.35 V` for 3 seconds. Because of **`v2.7.3` 2-stage debounce** (`15 min < 11.80 V` / `5 min < 11.10 V`), Relay 1 does **not** trip mid-cut!
   - When planning 3 hours of heavy sawing on a cloudy winter day, he turns the big **1-0-2 switch** `1 → 0 → 2` (Generator) and fires up the shed generator (note: Relay 3 stays happily powered from the 12 V Victron Load Output, so Wi-Fi/5G never even drops during the switchover!).
4. **Explores safety locks:**
   - Tries `/net off` in Telegram and `curl http://192.168.1.100/api/relay?net=off` → gets **`HTTP 403`** (`remote_off_disabled`)! Appreciates that he can't accidentally lock himself out remotely; `/net reset` (4 s power-cycle) still works.
   - Restarts the ESP32 after tinkering → **`v2.7.9` NVS boot-restore** detects `MANUAL` + `inv_on = true` (non-brownout) and restores **Relay 1 ON** immediately without dropping his workbench 230 V, and **`v2.7.6`** does **not** waste GoMo data on a boot speedtest.
5. **Departure:**
   - Returns 1-0-2 switch to `1` (Inverter), turns off the generator, confirms the **hidden parallel inverter key switch** is OFF (key stashed), presses **`[C]`** once on Page 0 → **Pine Tree** appears, Inverter OFF, Autarkie 2.0 ON.
   - Double-checks `/status` from his car on the way down the Randen ridge.

### UX Friction Points Found for Lukas
- **Hidden key switch bypass:** Clearly document on the cabinet that the parallel key switch bypasses **both** the `15m/5m` battery protection and the `24h` auto-OFF timer.
- **No direct 230 V / Generator sensing yet:** Adding the planned `DI0` / `DI1` 5 V wall-wart taps ([NOTES.md](./NOTES.md)) would let him see Inverter-vs-Generator state live from Zürich.

---

## Character 3 — *Bubu* (The Creature • Nocturnal Randen Badger-Moth, Zero Tech, Pure Chaos)

**Profile:** Fuzzy forest creature drawn indoors at 03:15 by the soft glow of the **Neon Alpine Pine** (`FROST_SLEEP`, `11.62 V`, red `NET` dot, blizzard outside). Cannot read German or English, communicates exclusively by headbutting tactile pushbuttons and nibbling cables.

### Chaos Trace & How the System Survives
| Bubu's Action | System Response | Outcome |
|---|---|---|
| **Flaps into `[B]` repeatedly** | Cycles Pages `0 → 1 → 2 → 3 → 4 → 5 → 0`. Under **Option A**, `[B]` **never** turns on the 6000 W Inverter. | **60 s later**, display calmly returns to Page 0. Zero power wasted. |
| **Headbutts `[A]` on Page 0** | Opens the **Control Menu** (`Autarkie 2.0`, `12V Net`, `Net Reset`, `Inverter`, `LED Strip`). | **30 s auto-exit** closes the menu cleanly if Bubu flutters off. |
| **Sits on `[C]` on Page 0 (worst case!)** | Flips `Autarkie OFF`, wakes Relay 3 (12 V Wi-Fi + 5G), and clicks **Relay 1 (Inverter) ON**. | **Self-correcting:**<br>1. Because battery is `11.62 V` (`< 11.80 V`), **15 min later** Relay 1 automatically cuts **OFF** + sends Marc a Telegram alert!<br>2. Even if battery were full (`12.6 V`), **24 h later** with no further button press, **24h Auto-OFF** kills Relay 1 + sends Telegram alert.<br>3. Marc can immediately tap `/inverter off` + `/autarky on` from Zürich as soon as Wi-Fi wakes! |
| **Squeezes behind the TP-Link / PoE cables & freezes the router** | No internet ping for **20 min** while Relay 3 is ON. | **Net Self-Heal Watchdog** performs an automatic **4 s Relay 3 reset** (max 1×/h). |
| **3-week January blizzard buries the panels** | Voltage drops `< 11.70 V` → `FROST_SLEEP`. Router sleeps, ESP32 keeps logging every 2 min to **20-byte LittleFS v2** (`/solar_buffer_v2.bin`, ~38.8 days capacity, now including `autarky_tier` & `relay3_net`). | Every **24 h**, the **Auto-Checkin** wakes Relay 3 for 5 min, sends a Telegram heartbeat, polls queued commands, and drains LittleFS back to Supabase! |
| **Chews a 12 V LED wire on the Load Output** | Victron SmartSolar MPPT 75|15 electronic short-circuit protection trips immediately. | Zero fire risk, StamPLC keeps running cleanly off its fused battery feed. |

### UX / Hardening Idea Found from Bubu
- If accidental button bumps on `[C]` ever happen in real life, switching `[C]` on Page 0 from *short-click* to a **1-second long-press** (with a brief progress bar) makes accidental toggles virtually impossible while staying 1-button simple for Nora and Lukas.

---

## Cross-Document Consistency Audit (2026-12-22)

| Document | Status After Audit | Key Findings / Updates |
|---|---|---|
| [`AUTARKIE_AND_THRESHOLDS.md`](./AUTARKIE_AND_THRESHOLDS.md) | ✅ Current (`v2.7.4` → minor drift) | Thresholds & 24h auto-OFF accurate. Minor follow-up: update header/button note for `v2.7.10` (`[A] Menu`, `[C]AUTO`, Pine emblem, NVS restore, 60 s auto-return). |
| [`README.md`](./README.md) | 🔄 **Updated now** | Updated bullets #4–#9 for 20-byte LittleFS v2 (with temps + Autarkie flags), 6 h speedtest active, Probe 1 = Stübli / Probe 2 = Keller, Relay 1 `15m/5m` + `24h` + NVS restore, Relay 3 NC 12 V Wi-Fi/5G, Telegram `/autarky` & `/net`, plus links to `AUTARKIE_AND_THRESHOLDS.md` & `GUEST_ARRIVAL_SCENARIOS.md`. |
| [`docs/stamplc_display_manual.md`](./docs/stamplc_display_manual.md) | 🔄 **Updated now** | Updated button table (Page 0 `[A] Menu`, `[C]AUTO:ON/OFF`; Page 1 `[C] Menu`; 60 s auto-return), debounced R1 guard (`15m/5m` + `24h` + NVS restore), Neon Alpine Pine emblem note, Probe 1/2 labels (`Stübli`/`Keller`), and LittleFS v2 note. |
| [`OFFLINE_RESILIENCE.md`](./OFFLINE_RESILIENCE.md) | 🔄 **Updated now** | Added Dec 2026 update banner covering 20-byte `/solar_buffer_v2.bin` (with Dallas temps & bit-packed `autarky_tier`/`relay3_net`), 12 V DC ~2.5–3.7 W router conversion, and updated `keepalive.yml` cadence (`every 4 days` → `every 2 days`). |
| [`SOLAR_SYSTEM_ARCHITECTURE.md`](./SOLAR_SYSTEM_ARCHITECTURE.md) | ℹ️ Historical baseline (Nov 2026) | Still describes pre-Dec-2026 230 V router wiring & lists 12 V PoE conversion as "planned" — accurate as original architecture record, superseded for live 12 V/Autarkie ops by `AUTARKIE_AND_THRESHOLDS.md`. |
| [`NETWORK_5G_INFRASTRUCTURE.md`](./NETWORK_5G_INFRASTRUCTURE.md) | ℹ️ Historical baseline (Nov 2026) | Same: excellent 5G/RF/ubus reference; power section reflects pre-12 V PoE state. |
| [`NOTES.md`](./NOTES.md) | ℹ️ Uncommitted local handoff | Captures future `DI0`/`DI1` inverter + 1-0-2 switch + presence ideas (left untouched/uncommitted per skill rules). |
