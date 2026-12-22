# RandeSolar — Autarkie 2.0 & Schutzschwellen-Referenz

- **Stand:** 2026-12-22
- **Firmware:** `v2.7.12-autarky-inv-off` ([src/stamplc_main.cpp](./src/stamplc_main.cpp))
- **Dashboard:** `v4.14` ([index.html](./index.html)) • **Mini Display:** `v2.5` ([mini.html](./mini.html))
- **Standort:** RandeLab Merishausen (857 m ü. M.)
- **Batteriebank:** 4× VOLTIC 95 Ah parallel = **380 Ah @ 12 V** (Blei-Säure) + Victron SmartSolar MPPT 75|15 + RDDSPON 6000W 230V Inverter

---

## 1. Hardware-Relaisbelegung & Stromversorgung

| Relais (M5Stack StamPLC) | Kontakt | Verbraucher | Verhalten & Ruhestrom |
|---|---|---|---|
| **Relay 1** (`ch 0`) | **NO** (Normally Open) | 6000W 230V Inverter Remote-Switch | **NVS Boot-Restore** nur im Presence-Modus (`!autarky && inv_on && !brownout`); im Autarkie-Modus immer AUS. Schaltet bei Unterspannung mit 2-Stufen-Debounce ab. |
| **Relay 2** (`ch 1`) | **NC** (Normally Closed) | 12V LED Strip (`Coco-Disco`) | Spule `0` = EIN (0 W Spulenstrom) |
| **Relay 3** (`ch 2`) | **NC** (Normally Closed) | **12V Wi-Fi Router + Teltonika TRB500 5G** (passives 12V PoE über Victron Load Output) | Spule `0` = EIN (0 W Spulenstrom). Gesamtlast ca. **`0.20–0.30 A` (~2.5–3.7 W)**. |
| **Relay 4** (`ch 3`) | — | Frei / Reserve | Unbelegt |

- **Victron SmartSolar MPPT 75|15 Load Output:** Im VictronConnect-Menü auf **`Always on`** gestellt, damit der integrierte *BatteryLife*-Algorithmus nicht gegen Autarkie 2.0 arbeitet und den 24h-Checkin nicht blockiert.
- **Idle-Verbrauch USB-PD:** Zwei eingesteckte, ungenutzte USB-PD-Stecker am Load Output ziehen laut Live-Telemetrie zusammen mit Router + 5G-Modem insgesamt nur `0.20–0.30 A`.
- **StamPLC Stromversorgung:** Direkt ab 12V-Batteriebus (abgesichert) versorgen, damit LittleFS auch bei abgeschaltetem Load Output weiterloggt.

---

## 2. Vollständige Schwellenwerte & Timer (`FW v2.7.12-autarky-inv-off`)

| Subsystem | Bedingung / Schwelle | Debounce / Timer | Aktion |
|---|---|---|---|
| **R3 — `LIVE_24_7`** | `>= 12.00 V` (Rückkehr ab `>= 12.35 V` oder `FLOAT`) | **5 Min.** Rückkehr-Debounce | 12V Wi-Fi + 5G dauerhaft EIN (0 W Spule) |
| **R3 — `ECO_5M_1H` / `ECO_SOLAR`** | `< 12.00 V` (ohne Anwesenheit & ohne Sonne) | **15 Min.** Abfall-Debounce | **Tag (Solarbonus):** EIN solange `solar_power >= 10 W` oder `charge_state >= 3` (**10 Min.** Wolkenpuffer)<br>**Nacht:** **5 Min. EIN / 55 Min. AUS** (Burst bis **15 Min.** verlängert, solange LittleFS-Puffer entleert wird) |
| **R3 — `FROST_SLEEP`** | `< 11.70 V` (ohne Anwesenheit & ohne Sonne) | **15 Min.** Abfall / **5 Min.** Rückkehr ab `>= 12.15 V` | R3 AUS bis Sonne wieder lädt; StamPLC loggt lokal in LittleFS v2 |
| **R3 — 24h Auto-Checkin** | R3 durchgehend **24h AUS** (in `MANUAL` & `FROST_SLEEP`) | **5 Min.** Online-Fenster | Weckt R3, sendet Telegram-Checkin, holt gequeuete Befehle ab, entleert LittleFS |
| **R1 — Inverter Stufe 1 (Soft)** | `< 11.80 V` (nur wenn R1 EIN) | **15 Min.** durchgehend | Schaltet R1 AUS + Beep + Telegram-Alert *(ignoriert kurze Werkzeug-/Wasserkocher-Spitzen)* |
| **R1 — Inverter Stufe 2 (Not-Aus)** | `< 11.10 V` (nur wenn R1 EIN) | **5 Min.** durchgehend | Schaltet R1 AUS + Beep + Telegram-Alert |
| **R1 — 24h Inaktivitäts-Auto-AUS** | Keine StamPLC-Taste (`A`/`B`/`C`) seit **24h** (bei R1 EIN) | **24h** (Reset bei jedem Tastendruck) | Schaltet R1 AUS + Beep + Telegram-Info |
| **Anwesenheits-Hold** | R1 EIN • Victron `external_load > 1.0 A` • StamPLC-Taste | Taste: **6h Hold** | Blockiert Eco- & Frost-Sleep-Übergänge |
| **Netz-Watchdog (Self-Heal)** | R3 EIN, aber kein Internet-Ping | **20 Min.** (max. **1×/h**) | Automatischer 4s Router-Reset (`net_resets++`) |
| **Remote-OFF-Sperre (R3)** | `/net off`, MQTT `state:false`, REST `net=off` / `r=3&state=0` | Permanent aktiv | Blockiert (`HTTP 403` / MQTT `blocked`). Nur **4s Reset** & **ON** fernbedienbar |
| **5G Speedtest (TRB500)** | Nur in `MANUAL` oder `LIVE_24_7` | Alle **6h** | Automatischer Ookla-Test (kein Boot-Test seit `v2.7.6`; im Eco/Frost-Modus pausiert) |
| **LCD Page 0 Auto-Return** | Seiten `1–5` ohne Tastendruck | **60 s** | Kehrt automatisch zu Seite 0 (`Coconut` / `Alpine Pine`) zurück |
| **ESP32 Task Watchdog** | Loop/Netzwerk hängt | **60 s** | Hardware-Reset (beim OTA-Start sauber abgemeldet) |

---

## 3. Autarkie 2.0 Zustandsautomat

```mermaid
stateDiagram-v2
    [*] --> MANUAL: "Boot (NVS autarky=false)"
    [*] --> LIVE_24_7: "Boot (NVS autarky=true)"

    MANUAL --> LIVE_24_7: "/autarky on • Menü • MQTT"
    LIVE_24_7 --> MANUAL: "/autarky off • Menü • MQTT"
    ECO_5M_1H --> MANUAL: "/autarky off"
    FROST_SLEEP --> MANUAL: "/autarky off"

    LIVE_24_7 --> ECO_5M_1H: "< 12.00 V für 15m (ohne Präsenz/Sonne)"
    ECO_5M_1H --> LIVE_24_7: ">= 12.35 V für 5m oder FLOAT"

    ECO_5M_1H --> ECO_SOLAR: "Tag: PV >= 10 W / Ladung (10m Hold)"
    ECO_SOLAR --> ECO_5M_1H: "Nacht / Wolken > 10m -> 5m/55m Takt"

    ECO_5M_1H --> FROST_SLEEP: "< 11.70 V für 15m (ohne Präsenz/Sonne)"
    FROST_SLEEP --> ECO_5M_1H: ">= 12.15 V für 5m"

    FROST_SLEEP --> CHECKIN_24H: "R3 durchgehend 24h AUS"
    CHECKIN_24H --> FROST_SLEEP: "Nach 5m (ohne Modusänderung)"
    CHECKIN_24H --> MANUAL: "Telegram /autarky off"
```

---

## 4. Inverter-Schutz (R1) & Paralleler Handschalter

- **NVS Boot-Restore & Autarkie-Schutz:** Das Aktivieren von Autarkie 2.0 über **jeden** Kanal (Seite 0 `[C]AUTO`, Control-Menü, Telegram `/autarky on`, Dashboard/Mini MQTT, REST) schaltet **Relay 1 (Inverter) immer AUS** und löscht den 6h-Tastendruck-Hold (`g_lastLocalButtonMs = 0`). Seit `v2.7.9` wird der Zustand von Relay 1 in NVS (`inv_on`) gespeichert und nach einem Neustart **nur im Presence-Modus ohne Brownout** (`!autarky && inv_on && esp_reset_reason() != ESP_RST_BROWNOUT`) wiederhergestellt; im Autarkie-Modus bleibt R1 beim Boot immer AUS. Fernbefehle (`/autarky off`, Mini `[C]`) schalten R1 nie automatisch ein — **nur** der physische 1-Klick-Toggle **`[C]AUTO`** auf Seite 0 vor Ort (`Autarkie ON → OFF`) startet R1 + weckt R3 direkt.
- **24h Inaktivitäts-Auto-AUS:** Solange Relay 1 EIN ist, setzt **jeder** physische Tastendruck am StamPLC (`A`, `B` oder `C`) einen 24h-Timer zurück. Erfolgt 24 Stunden lang kein Tastendruck, schaltet Relay 1 automatisch AUS und sendet eine Telegram-Info (`inv_idle_sec` in `/api/live`).
- **2-Stufen-Debounce gegen Spannungseinbruch:** Beim Starten von Elektrowerkzeugen oder Wasserkocher (80–150 A Spitze) sackt eine 12V-Bank kurzzeitig um `0.6–1.0 V` ab. Der Timer wird sofort zurückgesetzt, sobald die Spannung wieder über der Schwelle liegt.
- **Manueller Parallelschalter (aktuell nicht detektierbar):** Der parallel zu Relay 1 verdrahtete Handschalter überbrückt Relay 1 vollständig. Weder `relay1_inverter` noch `external_load` am MPPT 75|15 erkennen diesen Zustand. Eine Unterspannungsabschaltung über Relay 1 kann den manuell gebrückten Inverter **nicht** abschalten.
- **Geplante Lösung (siehe [NOTES.md](./NOTES.md)):** Ein altes 5V-USB-/12V-Netzteil direkt an einer 230V-Steckdose **vor dem 1-0-2-Umschalter** (Inverter-Ausgang) → optoisolierter StamPLC-Eingang **`DI0`** (`M5StamPLC.readPlcInput(0)`), optional zweites Netzteil für den Generator-Pfad an **`DI1`**.

---

## 5. Blei-Säure-Spannungen & Frostschutz — „Sind wir zu konservativ?"

Richtwerte für eine **unbelastete 12V-Blei-Säure-Batterie** (Ruhespannung, ca. 20 °C):

| Ruhespannung | Ca. SoC | Ungefährer Gefrierpunkt Elektrolyt | Bedeutung im RandeLab |
|---|---|---|---|
| **`12.70 V`** | ~100 % | ca. −65 °C | Voll geladen |
| **`12.40 V`** | ~75 % | ca. −38 °C | Guter Winter-Standard |
| **`12.20 V`** | ~50 % | ca. −21 °C | Untere Komfortgrenze für Zyklenfestigkeit |
| **`12.00 V`** | **~35 %** | ca. −15 °C | **`ECO (5m/1h)` Startschwelle** |
| **`11.70 V`** | **~15 %** | **ca. −8 °C** | **`FROST_SLEEP` Schwelle** |
| **`11.10 V`** | ~0 % | ~0 bis −4 °C | Tiefentladung / **Inverter Not-Aus (5m)** |

### Ehrliche Einordnung
1. **Autarkie 2.0 (`12.00 V` / `11.70 V` bei ~0.25 A Ruhestrom): NICHT zu konservativ.**
   Bei nur ~0.25 A Last entspricht die gemessene Spannung fast exakt der Ruhespannung. `12.00 V` ist bereits ~35 % SoC, `11.70 V` bereits ~15 % SoC mit realer Frostgefahr im ungeheizten Keller. Tieferes Entladen bei Abwesenheit kostet massiv Zyklenlebensdauer.
2. **Inverter Relay 1 (`11.80 V` für 15 Min. unter Dauerlast): JA, leicht konservativ.**
   Unter anhaltender 230V-Last (400–1000 W für Laptops, Licht, Werkzeuge) fällt die Klemmenspannung durch den Innenwiderstand leicht um `0.4–1.0 V` ab — ein zu 60–70 % gefüllter Akku kann also 15 Min. unter `11.80 V` liegen. Sollte Stufe 1 beim Arbeiten stören, ist ein Absenken von Stufe 1 auf **`11.50 V` (15 Min.)** bei unveränderter Stufe 2 (`11.10 V` / 5 Min.) gut vertretbar.

---

## 6. Bedienwege & Fernsteuerungs-Sicherheit

- **StamPLC Display (vor Ort):**
  - **Seite 0:** **`[A] Menu`** (Direktzugriff ins Control-Menü) • **`[B] Next >`** (Seiten `0–5`) • **`[C]AUTO:ON/OFF`** (1-Klick Ankunft/Abreise: `ON → OFF` weckt R3 + schaltet R1 lokal EIN und wechselt das Emblem von **Neon Alpine Pine + Sonne/Mond** zu **Neon Coconut**; `OFF → ON` schaltet R1 AUS + löscht den Präsenz-Hold). Automatische Rückkehr nach **60 s** zu Seite 0.
  - **Seite 1:** **`[A] Inv`** • **`[B] Next >`** • **`[C] Menu`** (`Autarkie 2.0`, `12V Net (R3)`, `Net Reset (4s)`, `Inverter (R1)`, `LED Strip (R2)`). Dauerhaftes Ausschalten von R3 ist nur hier lokal möglich (mit 24h-Auto-Checkin).
  - *Praxis-Leitfaden:* Siehe [GUEST_ARRIVAL_SCENARIOS.md](./GUEST_ARRIVAL_SCENARIOS.md) (inkl. 30-Sek.-Wandkarte).
- **Online-Dashboard (`v4.14`):** Panel 5 (*Winter-Autarkie 2.0*) mit Buttons `🔋 Autarkie`, `🏠 24/7`, `🔄 Net Rst` sowie Plot 5 (*Status- & R3-Verlauf*).
- **Mini Display (`mini.html` `v2.5`):** Live-MQTT + ACK, Seite 0 `[A] Menu` / `[C]AUTO` (schaltet R1 fernbedient **nicht** automatisch ein), Seite 1 `[C] Menu` (Taste `M`) und klickbare DIN-Klemmen oben (`R3 • NET` löst sicher einen 4s-Reset aus).
- **Telegram (`@RandeSolarBot`):** Warteschlange auf Telegram-Servern! Nachrichten wie **`/autarky off`** kommen auch während des Eco-Schlafs an und werden beim nächsten 5-Min.-Aufwachen (oder beim 24h-Checkin) verarbeitet.
  - `/autarky` | `/autarky on` | `/autarky off`
  - `/net` | `/net reset` | `/net on` *(`/net off` gesperrt)*
  - `/inverter on` | `/inverter off` | `/inverter toggle`
- **MQTT (`wss://broker.hivemq.com:8884/mqtt`):** Topics `randelab/solar/telemetry`, `randelab/solar/cmd`, `randelab/solar/ack`. **Achtung:** Browser-MQTT ist QoS 0 (nicht gequeuet während Eco-Schlaf).
- **Lokal REST:** `http://192.168.1.100/api/live` und `/api/relay?autarky=1|0`, `/api/relay?net=reset|on`, `/api/relay?r=1&state=1|0`.

---

## 7. Datenaufzeichnung (LittleFS v2 & Supabase)

- **Supabase Tabelle `solar_telemetry`:** Seit `v2.7.2-autarky-log` werden **`autarky_tier`** (`smallint`: `0=MANUAL`, `1=LIVE_24_7`, `2=ECO`, `3=FROST_SLEEP`) und **`relay3_net`** (`boolean`) bei jeder 2-Minuten-Messung gespeichert.
- **LittleFS Offline-Puffer (`/solar_buffer_v2.bin`):** Exakt gleicher **20-Byte-Record** (`OfflineSolarRecord`). Die freien Bits in `flags` kodieren:
  - Bit `0`: NTP-Zeit gültig
  - Bit `1`: `temp_dallas1` (`Stübli`) gültig
  - Bit `2`: `temp_dallas2` (`Keller`) gültig
  - Bits `3–4`: `autarky_tier` (`0..3`)
  - Bit `5`: `relay3_net` (`1=ON`, `0=OFF`)
  - Bit `6`: Autarkie-Metadaten gültig (Unterscheidung zu älteren Records vor `v2.7.2`)
- **Graph-Darstellung:** Plot 5 im Dashboard zeigt die komplette Historie (`10 min` bis `1 Monat`) als Stufenverlauf inkl. lokal gepufferter Schlaf- und Frostschutzphasen nach dem Drain.
