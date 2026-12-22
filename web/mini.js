// M5Stack StamPLC 1.14" Hardware Display Simulator ("Mini")
// Pixel-accurate replication of StamPLC firmware graphics, states & sound

const CANVAS_WIDTH = 240;
const CANVAS_HEIGHT = 135;

// Audio Context for Piezo Buzzer Emulation
let audioCtx = null;
let soundEnabled = true;

function initAudio() {
  if (!audioCtx) {
    const AudioContext = window.AudioContext || window.webkitAudioContext;
    if (AudioContext) audioCtx = new AudioContext();
  }
  if (audioCtx && audioCtx.state === 'suspended') {
    audioCtx.resume();
  }
}

function playTone(freq, durationMs) {
  if (!soundEnabled) return;
  initAudio();
  if (!audioCtx) return;

  try {
    const osc = audioCtx.createOscillator();
    const gain = audioCtx.createGain();

    osc.type = 'triangle'; // Crisp retro piezoelectric buzzer
    osc.frequency.setValueAtTime(freq, audioCtx.currentTime);

    gain.gain.setValueAtTime(0.12, audioCtx.currentTime);
    gain.gain.exponentialRampToValueAtTime(0.001, audioCtx.currentTime + (durationMs / 1000));

    osc.connect(gain);
    gain.connect(audioCtx.destination);

    osc.start();
    osc.stop(audioCtx.currentTime + (durationMs / 1000));
  } catch (e) {
    console.warn('Audio tone error:', e);
  }
}

// Hardware State Variables (Mirrors stamplc_main.cpp v2.7-autarky2)
let g_lcd_page = 0; // 0=Coconut, 1=Solar, 2=Network, 3=5G, 4=Meteo, 5=Temp
let g_relay1_inverter = false;
let g_led_strip_on = true;
let g_relay3_net_on = true;
let g_autarkyMode = false;
let g_autarkyTier = 0; // 0=MANUAL, 1=LIVE_24_7, 2=ECO_5M_1H, 3=FROST_SLEEP
let g_autarkyTierStr = 'MANUAL';
let g_solarDayActive = false;
let g_inControlMenu = false;
let g_menuSelected = 0; // 0..5
let g_lastActivity = "";
let g_lastActivityColor = "#00f5ff";
let g_lastActivityTime = 0;
let g_lastSyncEpochMs = Date.now();
let g_mqttConnected = false;
let g_mqttBrokerConnected = false;
let g_lastMqttRxMs = 0;
let g_pendingAckTimer = null;
let mqttClient = null;

function getAutarkyTierStr() {
  if (!g_autarkyMode || g_autarkyTier === 0) return 'MANUAL';
  if (g_autarkyTier === 1) return 'LIVE_24_7';
  if (g_autarkyTier === 2) return g_solarDayActive ? 'ECO_SOLAR' : 'ECO_5M_1H';
  if (g_autarkyTier === 3) return 'FROST_SLEEP';
  return g_autarkyTierStr || 'MANUAL';
}

// Telemetry State
let g_data = {
  solar_power: 0,
  battery_voltage: 12.85,
  battery_current: 0.0,
  yield_today_wh: 0,
  external_load: 0.0,
  charge_state: 0,
  state_str: 'OFF',
  rssi: -74,
  wifi_ssid: 'RandeLab-Main',
  ip: '192.168.1.100',
  gw_ping_ms: 12,
  buffered_records: 0,
  cell_operator: 'GoMo',
  cell_mode: '5G NSA',
  cell_band: 'n78/B3',
  cell_rsrp: -78,
  cell_sinr: 18,
  cell_temp: 34.2,
  cell_down_mbps: 0,
  cell_up_mbps: 0,
  wx_temp: 8.4,
  wx_solar_wm2: 0,
  wx_cloud_pct: 75,
  wx_rain_mm: 0.0,
  wx_humidity: 78,
  wx_wind_kmh: 12.4,
  wx_pressure: 924.5,
  temp_dallas1: 10.9,
  temp_dallas2: -999,
  temp_plc: 24.5
};

// Colors (Matches TFT_* colors from ST7789 display)
const TFT_BLACK     = "#000000";
const TFT_WHITE     = "#FFFFFF";
const TFT_YELLOW    = "#FFD400";
const TFT_GREEN     = "#00E676";
const TFT_DARKGREEN = "#007A3D";
const TFT_CYAN      = "#00F5FF";
const TFT_RED       = "#FF1744";
const TFT_MAROON    = "#800000";
const TFT_NAVY      = "#0b1d3a";
const TFT_LIGHTGREY = "#D4D4D4";
const TFT_DARKGREY  = "#4a5568";
const TFT_ORANGE    = "#FF9100";

// RandeChistli 7-Segment Color Table (Pixel 7 Bottom to Pixel 1 Top)
const CHISTLI_COLORS = [
  "rgb(0, 30, 225)",   // Pixel 7 (~4°C):  Deep Electric Blue
  "rgb(0, 111, 144)",  // Pixel 6 (~8°C):  Cyan-Blue
  "rgb(0, 189, 66)",   // Pixel 5 (~13°C): Teal / Aqua-Green
  "rgb(15, 240, 0)",   // Pixel 4 (~17°C): Lime Green
  "rgb(93, 162, 0)",   // Pixel 3 (~21°C): Yellow-Amber
  "rgb(174, 81, 0)",   // Pixel 2 (~25°C): Orange-Flame
  "rgb(252, 3, 0)"     // Pixel 1 (~30°C): Hot Red
];

function setLcdActivity(text, color = "#00f5ff") {
  g_lastActivity = text;
  g_lastActivityColor = color;
  g_lastActivityTime = Date.now();
  renderLcdDashboard();
}

function getChargeStateName(state) {
  switch (Number(state)) {
    case 0: return "OFF";
    case 2: return "FAULT";
    case 3: return "BULK";
    case 4: return "ABSORPTION";
    case 5: return "FLOAT";
    case 252: return "EXT CONTROL";
    default: return "OFF";
  }
}

// ==================== LCD GRAPHICS RENDERING ====================
let canvas, ctx;

function initDisplay() {
  canvas = document.getElementById('lcdCanvas');
  if (!canvas) return;
  ctx = canvas.getContext('2d');
  ctx.imageSmoothingEnabled = false;
  canvas.addEventListener('click', (e) => {
    if (!g_inControlMenu) return;
    const rect = canvas.getBoundingClientRect();
    const y = (e.clientY - rect.top) * (CANVAS_HEIGHT / rect.height);
    const idx = Math.floor((y - 17) / 16);
    if (idx >= 0 && idx <= 5) {
      g_menuSelected = idx;
      playTone(2000, 60);
      executeMenuSelection();
      renderLcdDashboard();
    }
  });
  renderLcdDashboard();
}

function drawLcdHeader(title, pageStr) {
  ctx.fillStyle = TFT_BLACK;
  ctx.fillRect(0, 0, CANVAS_WIDTH, CANVAS_HEIGHT);

  // Top Left Header
  ctx.fillStyle = TFT_CYAN;
  ctx.font = '700 10px "JetBrains Mono", monospace';
  ctx.textAlign = 'left';
  ctx.fillText(`${title} ${pageStr}`, 4, 12);

  // Top Right Activity / Autarkie 2.0 Tag (mirrors stamplc_main.cpp v2.7)
  const now = Date.now();
  if (now - g_lastActivityTime < 3000) {
    ctx.fillStyle = g_lastActivityColor;
    ctx.fillRect(136, 2, 100, 14);
    ctx.fillStyle = TFT_BLACK;
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    ctx.fillText(g_lastActivity, 186, 12);
  } else if (g_autarkyMode) {
    ctx.font = '800 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    if (g_autarkyTier === 1) {
      ctx.fillStyle = TFT_DARKGREEN;
      ctx.fillRect(136, 2, 100, 14);
      ctx.fillStyle = TFT_WHITE;
      ctx.fillText('A2: 24/7 LIVE', 186, 12);
    } else if (g_autarkyTier === 2 && g_solarDayActive) {
      ctx.fillStyle = TFT_DARKGREEN;
      ctx.fillRect(136, 2, 100, 14);
      ctx.fillStyle = TFT_YELLOW;
      ctx.fillText('A2: ECO+SUN', 186, 12);
    } else if (g_autarkyTier === 2) {
      ctx.fillStyle = TFT_NAVY;
      ctx.fillRect(136, 2, 100, 14);
      ctx.fillStyle = TFT_CYAN;
      ctx.fillText('A2: ECO 5m/1h', 186, 12);
    } else {
      ctx.fillStyle = TFT_MAROON;
      ctx.fillRect(136, 2, 100, 14);
      ctx.fillStyle = TFT_WHITE;
      ctx.fillText('A2: FROST SLP', 186, 12);
    }
  } else if (g_relay1_inverter) {
    ctx.fillStyle = TFT_DARKGREEN;
    ctx.fillRect(146, 2, 90, 14);
    ctx.fillStyle = TFT_WHITE;
    ctx.font = '800 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    ctx.fillText('INV 230V: ON', 191, 12);
  } else {
    ctx.fillStyle = g_relay3_net_on ? TFT_NAVY : TFT_MAROON;
    ctx.fillRect(146, 2, 90, 14);
    ctx.fillStyle = g_relay3_net_on ? TFT_CYAN : TFT_WHITE;
    ctx.font = '800 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    ctx.fillText(g_relay3_net_on ? '12V NET: ON' : '12V NET: OFF', 191, 12);
  }

  // Header Divider
  ctx.fillStyle = TFT_DARKGREY;
  ctx.fillRect(0, 18, CANVAS_WIDTH, 1);
}

// ==================== CONTROL MENU (v2.7-autarky2) ====================
function drawControlMenu() {
  if (!ctx) return;
  ctx.fillStyle = TFT_BLACK;
  ctx.fillRect(0, 0, CANVAS_WIDTH, CANVAS_HEIGHT);

  // Header
  ctx.fillStyle = TFT_CYAN;
  ctx.font = '700 10px "JetBrains Mono", monospace';
  ctx.textAlign = 'left';
  ctx.fillText(`CONTROL MENU • ${getAutarkyTierStr()}`, 4, 11);

  ctx.fillStyle = TFT_DARKGREY;
  ctx.fillRect(0, 14, CANVAS_WIDTH, 1);

  const items = [
    `Autarkie 2.0: ${g_autarkyMode ? 'ON' : 'OFF'}`,
    `12V Net (R3): ${g_relay3_net_on ? 'ON' : 'OFF'}`,
    'Net Reset (4s)',
    `Inverter(R1): ${g_relay1_inverter ? 'ON' : 'OFF'}`,
    `LED Strip(R2):${g_led_strip_on ? 'ON' : 'OFF'}`,
    '[EXIT]'
  ];

  ctx.font = '700 10px "JetBrains Mono", monospace';
  ctx.textAlign = 'left';
  for (let i = 0; i < items.length; i++) {
    const y = 17 + i * 16;
    if (i === g_menuSelected) {
      ctx.fillStyle = (i === 5) ? TFT_MAROON : TFT_NAVY;
      ctx.fillRect(2, y - 1, 236, 15);
      ctx.fillStyle = TFT_YELLOW;
      ctx.fillText(`> ${items[i]}`, 8, y + 10);
    } else {
      ctx.fillStyle = (i === 5) ? TFT_RED : TFT_WHITE;
      ctx.fillText(`  ${items[i]}`, 8, y + 10);
    }
  }

  ctx.fillStyle = TFT_DARKGREY;
  ctx.fillRect(0, 116, CANVAS_WIDTH, 1);
  ctx.fillStyle = TFT_ORANGE;
  ctx.font = '700 9px "JetBrains Mono", monospace';
  ctx.textAlign = 'center';
  ctx.fillText('[A] Up    [B] Select    [C] Down', CANVAS_WIDTH / 2, 128);
}

function openControlMenu() {
  g_inControlMenu = true;
  g_menuSelected = 0;
  playTone(1600, 45);
  renderLcdDashboard();
}

function closeControlMenu() {
  g_inControlMenu = false;
  playTone(1200, 35);
  renderLcdDashboard();
}

function toggleControlMenu() {
  if (g_inControlMenu) closeControlMenu();
  else openControlMenu();
}

function executeMenuSelection() {
  if (g_menuSelected === 0) {
    const next = !g_autarkyMode;
    sendHardwareCmd(
      { action: 'autarky', state: next },
      `autarky=${next ? 1 : 0}`,
      `Autarkie 2.0 ${next ? 'ON' : 'OFF'}`
    );
    g_autarkyMode = next;
    g_autarkyTier = next ? 1 : 0;
    g_autarkyTierStr = next ? 'LIVE_24_7' : 'MANUAL';
  } else if (g_menuSelected === 1) {
    if (g_relay3_net_on) {
      playTone(320, 140);
      setLcdActivity('OFF LOCKED', TFT_ORANGE);
      setCmdStatus('🛡️ Remote-OFF gesperrt — nutze Net Reset (4s)!');
      return;
    }
    sendHardwareCmd(
      { action: 'net', state: true },
      'net=on',
      '12V Net (R3) ON'
    );
    g_relay3_net_on = true;
  } else if (g_menuSelected === 2) {
    const ok = confirm(
      '12V Wi-Fi & 5G Router (Relais 3 NC) für 4 Sekunden hart neu starten?\nVerbindung ist ca. 45–60s unterbrochen.'
    );
    if (!ok) return;
    sendHardwareCmd(
      { action: 'net', state: 'reset' },
      'net=reset',
      'Net Reset (4s)'
    );
    g_inControlMenu = false;
    setLcdActivity('NET RESET', TFT_ORANGE);
  } else if (g_menuSelected === 3) {
    const next = !g_relay1_inverter;
    sendHardwareCmd(
      { action: 'inverter', state: next },
      `inverter=${next ? 1 : 0}`,
      `Inverter (R1) ${next ? 'ON' : 'OFF'}`
    );
    g_relay1_inverter = next;
  } else if (g_menuSelected === 4) {
    const next = !g_led_strip_on;
    sendHardwareCmd(
      { action: 'strip', state: next },
      `strip=${next ? 'on' : 'off'}`,
      `LED Strip (R2) ${next ? 'ON' : 'OFF'}`
    );
    g_led_strip_on = next;
  } else {
    g_inControlMenu = false;
  }
}

function drawRandeChistliTempBar(barX, startY, barW, segH, segGap, temp) {
  let tLong = Math.round(temp);
  if (tLong < 4) tLong = 4;
  if (tLong > 30) tLong = 30;
  let showPixel = Math.round((tLong - 4) * (1 - 7) / (30 - 4) + 7);
  if (showPixel < 1) showPixel = 1;
  if (showPixel > 7) showPixel = 7;
  let activeFromBottom = 7 - showPixel + 1;

  for (let i = 0; i < 7; i++) {
    const segIdx = 6 - i;
    const y = startY + i * (segH + segGap);
    const color = CHISTLI_COLORS[segIdx];

    if (segIdx + 1 <= activeFromBottom) {
      ctx.fillStyle = color;
      ctx.fillRect(barX, y, barW, segH);
      if (segIdx + 1 === activeFromBottom) {
        // Top active segment highlight
        ctx.strokeStyle = '#ffffff';
        ctx.lineWidth = 1;
        ctx.strokeRect(barX, y, barW, segH);
        ctx.fillStyle = '#ffffff';
        ctx.fillRect(barX + 3, y + 2, barW - 6, segH - 4);
      }
    } else {
      ctx.fillStyle = '#17202a';
      ctx.fillRect(barX, y, barW, segH);
      ctx.strokeStyle = '#2c3e50';
      ctx.lineWidth = 1;
      ctx.strokeRect(barX, y, barW, segH);
    }
  }

  // Pixel 0 Status LED at bottom
  const statusY = startY + 7 * (segH + segGap) + 1;
  ctx.fillStyle = '#55ff55';
  ctx.fillRect(barX, statusY, barW, segH);
  ctx.fillStyle = '#ffffff';
  ctx.fillRect(barX + 4, statusY + 2, barW - 8, segH - 4);

  // Temperature readout above VU bar
  if (temp > -40) {
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.font = '700 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillText(`${Math.round(temp)}C`, barX - 1, startY - 4);
  }
}

function drawNeonCoconutLogo(cx, cy, v, a, load, state) {
  // Determine active teeth based on battery voltage / state
  let activeTeeth = 0;
  if (state === 5 || v >= 13.0) activeTeeth = 7;
  else if (v >= 12.6) activeTeeth = 6;
  else if (v >= 12.4) activeTeeth = 5;
  else if (v >= 12.2) activeTeeth = 4;
  else if (v >= 12.0) activeTeeth = 3;
  else if (v >= 11.8) activeTeeth = 2;
  else activeTeeth = 1;

  // Colors
  const brightPink = '#ff1e96';
  const dimPink    = '#661a40';

  let cocoColor = '#00dcff'; // Default standby ice blue
  if (state === 3) cocoColor = '#39ff14'; // Bulk neon spring green
  else if (state === 4) cocoColor = '#ffdc00'; // Absorption gold
  else if (state === 5) cocoColor = '#00ffff'; // Float cyan

  // Pinion Wheel Teeth (7 teeth around coconut)
  const teethDeg = [135, 180, 225, 270, 315, 360, 405];
  const R_OUT = 47;
  const R_IN  = 36;
  const DEG_TO_RAD = Math.PI / 180;

  for (let i = 0; i < 7; i++) {
    const isBright = i < activeTeeth;
    ctx.strokeStyle = isBright ? brightPink : dimPink;
    ctx.lineWidth = isBright ? 2.5 : 1.5;

    const tRad = teethDeg[i] * DEG_TO_RAD;
    const hw = 9 * DEG_TO_RAD;
    const rw = 14 * DEG_TO_RAD;

    const pV1X = cx + R_IN  * Math.cos(tRad - rw);
    const pV1Y = cy + R_IN  * Math.sin(tRad - rw);
    const pC1X = cx + R_OUT * Math.cos(tRad - hw);
    const pC1Y = cy + R_OUT * Math.sin(tRad - hw);
    const pC2X = cx + R_OUT * Math.cos(tRad + hw);
    const pC2Y = cy + R_OUT * Math.sin(tRad + hw);
    const pV2X = cx + R_IN  * Math.cos(tRad + rw);
    const pV2Y = cy + R_IN  * Math.sin(tRad + rw);

    ctx.beginPath();
    ctx.moveTo(pV1X, pV1Y);
    ctx.lineTo(pC1X, pC1Y);
    ctx.lineTo(pC2X, pC2Y);
    ctx.lineTo(pV2X, pV2Y);
    ctx.stroke();
  }

  // Coconut Outline Body
  ctx.strokeStyle = cocoColor;
  ctx.lineWidth = 2.5;
  ctx.beginPath();
  ctx.arc(cx, cy, 24, 0.3 * Math.PI, 1.8 * Math.PI);
  ctx.stroke();

  // Straw in Electric Yellow
  ctx.strokeStyle = '#ffff32';
  ctx.lineWidth = 2.5;
  ctx.beginPath();
  ctx.moveTo(cx + 8, cy - 14);
  ctx.lineTo(cx + 28, cy - 42);
  ctx.stroke();
}

function drawNeonAutarkyLogo(cx, cy, tier, solarDay) {
  if (!ctx) return;

  let ringCore = '#00ff82';
  let ringGlow = '#004623';
  let pineCore = '#39ff14';
  let lbl = 'AUTARKIE';

  if (tier === 1) {
    ringCore = '#00ff82'; ringGlow = '#004623'; pineCore = '#39ff14'; lbl = 'AUTARKIE';
  } else if (tier === 2) {
    ringCore = TFT_YELLOW; ringGlow = '#5a4600'; pineCore = '#78ff3c'; lbl = solarDay ? 'ECO + SUN' : 'ECO 5m/1h';
  } else {
    ringCore = TFT_RED; ringGlow = '#5a0014'; pineCore = TFT_CYAN; lbl = 'FROST SLP';
  }

  // Outer neon medallion ring
  ctx.strokeStyle = ringGlow;
  ctx.lineWidth = 4;
  ctx.beginPath();
  ctx.arc(cx, cy, 43, 0, Math.PI * 2);
  ctx.stroke();

  ctx.strokeStyle = ringCore;
  ctx.lineWidth = 1.5;
  ctx.beginPath();
  ctx.arc(cx, cy, 43, 0, Math.PI * 2);
  ctx.stroke();

  // 3-tier Neon Alpine Pine Tree
  const tx = cx - 4;
  const tiers = [
    [[tx, cy - 32], [tx - 12, cy - 13], [tx + 12, cy - 13]],
    [[tx, cy - 21], [tx - 17, cy + 2],  [tx + 17, cy + 2]],
    [[tx, cy - 8],  [tx - 22, cy + 18], [tx + 22, cy + 18]]
  ];
  tiers.forEach((tri) => {
    ctx.beginPath();
    ctx.moveTo(tri[0][0], tri[0][1]);
    ctx.lineTo(tri[1][0], tri[1][1]);
    ctx.lineTo(tri[2][0], tri[2][1]);
    ctx.closePath();
    ctx.fillStyle = '#00371c';
    ctx.fill();
    ctx.strokeStyle = pineCore;
    ctx.lineWidth = 1.5;
    ctx.stroke();
  });

  // Trunk
  ctx.fillStyle = '#b46e28';
  ctx.fillRect(tx - 4, cy + 18, 8, 10);

  // Sky accent: Sun (solar bonus) or Crescent Moon + stars
  const sx = cx + 21;
  const sy = cy - 20;
  if (solarDay) {
    ctx.fillStyle = TFT_YELLOW;
    ctx.beginPath();
    ctx.arc(sx, sy, 6, 0, Math.PI * 2);
    ctx.fill();
    ctx.strokeStyle = TFT_YELLOW;
    ctx.lineWidth = 1.2;
    for (let a = 0; a < 8; a++) {
      const rad = a * (Math.PI / 4);
      ctx.beginPath();
      ctx.moveTo(sx + Math.cos(rad) * 8, sy + Math.sin(rad) * 8);
      ctx.lineTo(sx + Math.cos(rad) * 11, sy + Math.sin(rad) * 11);
      ctx.stroke();
    }
  } else {
    ctx.fillStyle = TFT_YELLOW;
    ctx.beginPath();
    ctx.arc(sx, sy, 7, 0, Math.PI * 2);
    ctx.fill();
    ctx.fillStyle = TFT_BLACK;
    ctx.beginPath();
    ctx.arc(sx + 3, sy - 2, 6, 0, Math.PI * 2);
    ctx.fill();
    ctx.fillStyle = TFT_WHITE;
    ctx.fillRect(sx - 9, sy - 11, 2, 2);
    ctx.fillRect(sx + 7, sy + 12, 2, 2);
  }

  // Centered caption below medallion
  ctx.fillStyle = ringCore;
  ctx.font = '800 9px "JetBrains Mono", monospace';
  ctx.textAlign = 'center';
  ctx.fillText(lbl, cx, 110);
}

function drawPage0AutarkySymbol() {
  if (!ctx) return;

  if (g_autarkyMode) {
    let col = TFT_GREEN;
    let bars = 3;
    let lbl = 'AUTO';

    if (g_autarkyTier === 1) {
      col = TFT_GREEN; bars = 3; lbl = 'AUTO';
    } else if (g_autarkyTier === 2) {
      col = TFT_YELLOW; bars = 2; lbl = g_solarDayActive ? 'SUN' : 'ECO';
    } else {
      col = TFT_RED; bars = 1; lbl = 'SLP';
    }

    // Battery cap & double outline
    ctx.fillStyle = col;
    ctx.fillRect(213, 10, 10, 3);
    ctx.strokeStyle = col;
    ctx.lineWidth = 2;
    ctx.strokeRect(208, 14, 20, 28);

    // Charge bars (bottom up)
    if (bars >= 1) ctx.fillRect(211, 34, 14, 6);
    if (bars >= 2) ctx.fillRect(211, 26, 14, 6);
    if (bars >= 3) ctx.fillRect(211, 18, 14, 6);

    ctx.fillStyle = col;
    ctx.font = '800 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    ctx.fillText(lbl, 218, 55);
  } else {
    // Muted house outline = MANUAL / Present mode
    ctx.strokeStyle = TFT_DARKGREY;
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    ctx.moveTo(218, 11);
    ctx.lineTo(206, 24);
    ctx.lineTo(230, 24);
    ctx.closePath();
    ctx.stroke();
    ctx.strokeRect(209, 24, 18, 18);

    ctx.fillStyle = TFT_CYAN;
    ctx.fillRect(215, 32, 6, 10);

    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.font = '800 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'center';
    ctx.fillText('MAN', 218, 55);
  }

  // Tiny Relay 3 (12V Net) dot
  const netCol = g_relay3_net_on ? TFT_CYAN : TFT_RED;
  ctx.fillStyle = netCol;
  ctx.beginPath();
  ctx.arc(208, 69, 3, 0, Math.PI * 2);
  ctx.fill();
  ctx.font = '700 8px "JetBrains Mono", monospace';
  ctx.textAlign = 'left';
  ctx.fillText('NET', 214, 72);
}

function renderLcdDashboard() {
  if (!ctx) return;

  if (g_inControlMenu) {
    drawControlMenu();
    updateHardwareControlsUI();
    return;
  }

  if (g_lcd_page === 0) {
    // ==================== PAGE 0: COCONUT ====================
    ctx.fillStyle = TFT_BLACK;
    ctx.fillRect(0, 0, CANVAS_WIDTH, CANVAS_HEIGHT);

    // Centerpiece Emblem: Neon Alpine Pine (Autarkie ON) or Neon Coconut (Home/Present)
    if (g_autarkyMode) {
      drawNeonAutarkyLogo(120, 54, g_autarkyTier, g_solarDayActive);
    } else {
      drawNeonCoconutLogo(120, 56, g_data.battery_voltage, g_data.battery_current, g_data.external_load, g_data.charge_state);
    }

    // RandeChistli 8-pixel Temperature Bar on Left
    const currentTemp = (g_data.temp_dallas1 > -50) ? g_data.temp_dallas1 : g_data.temp_plc;
    drawRandeChistliTempBar(10, 17, 12, 9, 3, currentTemp);

    // Autarkie 2.0 Mode Symbol & 12V NET Indicator (right side)
    drawPage0AutarkySymbol();

    // Bottom Navigation Line
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 118, CANVAS_WIDTH, 1);

    ctx.font = '800 10px "JetBrains Mono", monospace';
    // Btn A: Control Menu
    ctx.fillStyle = TFT_YELLOW;
    ctx.textAlign = 'left';
    ctx.fillText('[A] Menu', 4, 129);

    // Btn B: Next
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next >", 120, 129);

    // Btn C: 1-Click Autarkie / Home Toggle
    ctx.fillStyle = g_autarkyMode ? TFT_GREEN : TFT_CYAN;
    ctx.textAlign = 'right';
    ctx.fillText(`[C]AUTO:${g_autarkyMode ? 'ON' : 'OFF'}`, 236, 129);

  } else if (g_lcd_page === 1) {
    // ==================== PAGE 1: SOLAR & BATTERY ====================
    drawLcdHeader("RANDESOLAR", "[P1/5]");

    // Row 1: Solar Power (Watts) & Daily Yield (Wh)
    ctx.fillStyle = TFT_YELLOW;
    ctx.font = '900 24px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillText(`${Math.round(g_data.solar_power)}W`, 4, 42);

    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.font = '700 14px "JetBrains Mono", monospace';
    ctx.fillText(`${Math.round(g_data.yield_today_wh)}Wh`, 115, 38);

    // Row 2: Battery Voltage & Current
    const v = g_data.battery_voltage;
    const vColor = (v >= 12.8) ? TFT_GREEN : ((v >= 11.8) ? TFT_ORANGE : TFT_RED);
    ctx.fillStyle = vColor;
    ctx.font = '900 24px "JetBrains Mono", monospace';
    ctx.fillText(`${v.toFixed(2)}V`, 4, 72);

    ctx.fillStyle = TFT_WHITE;
    ctx.font = '700 14px "JetBrains Mono", monospace';
    const currStr = (g_data.battery_current >= 0 ? '+' : '') + Number(g_data.battery_current).toFixed(1) + 'A';
    ctx.fillText(currStr, 120, 68);

    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 80, CANVAS_WIDTH, 1);

    // Row 3: Charge State & BLE RSSI
    ctx.fillStyle = TFT_CYAN;
    ctx.font = '700 13px "JetBrains Mono", monospace';
    ctx.fillText(getChargeStateName(g_data.charge_state), 4, 98);

    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'right';
    ctx.fillText(`${g_data.rssi}dBm`, 236, 98);

    // Footer
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 108, CANVAS_WIDTH, 1);
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillStyle = g_relay1_inverter ? TFT_GREEN : TFT_RED;
    ctx.fillText(`[A]INV:${g_relay1_inverter ? 'ON' : 'OFF'}`, 4, 124);
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next P2", 120, 124);
    ctx.fillStyle = TFT_YELLOW;
    ctx.textAlign = 'right';
    ctx.fillText("[C] Menu", 236, 124);

  } else if (g_lcd_page === 2) {
    // ==================== PAGE 2: NETWORK & SYNC ====================
    drawLcdHeader("NETWORK & SYNC", "[P2/5]");

    ctx.font = '700 13px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillStyle = TFT_WHITE;
    ctx.fillText(`WiFi: ${g_data.wifi_ssid}`, 4, 36);

    ctx.fillText(`IP: ${g_data.ip}`, 4, 56);

    ctx.fillStyle = g_mqttConnected ? TFT_GREEN : TFT_RED;
    ctx.fillText(`MQTT: ${g_mqttConnected ? 'CONNECTED' : 'STANDBY'}`, 4, 76);

    ctx.fillStyle = TFT_WHITE;
    ctx.fillText(`Buf:${g_data.buffered_records}rec Ping:${g_data.gw_ping_ms}ms`, 4, 96);

    // Footer
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 108, CANVAS_WIDTH, 1);
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText("[A] Menu", 4, 124);
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next P3", 120, 124);
    ctx.fillStyle = TFT_GREEN;
    ctx.textAlign = 'right';
    ctx.fillText("[C] Refresh", 236, 124);

  } else if (g_lcd_page === 3) {
    // ==================== PAGE 3: TELTONIKA 5G ====================
    drawLcdHeader("TELTONIKA 5G", "[P3/5]");

    ctx.font = '700 13px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillStyle = TFT_CYAN;
    ctx.fillText(`${g_data.cell_operator} • ${g_data.cell_mode}`, 4, 36);

    ctx.fillStyle = TFT_WHITE;
    ctx.fillText(`Band: ${g_data.cell_band}`, 4, 56);

    ctx.fillStyle = TFT_GREEN;
    ctx.fillText(`RSRP:${g_data.cell_rsrp} SINR:${g_data.cell_sinr}dB`, 4, 76);

    ctx.fillStyle = TFT_YELLOW;
    if (g_data.cell_down_mbps > 0) {
      ctx.fillText(`Spd: ${Math.round(g_data.cell_down_mbps)}M v / ${Math.round(g_data.cell_up_mbps)}M ^`, 4, 96);
    } else {
      ctx.fillText(`Modem Temp: ${Number(g_data.cell_temp).toFixed(1)} C`, 4, 96);
    }

    // Footer
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 108, CANVAS_WIDTH, 1);
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText("[A] Ping", 4, 124);
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next P4", 120, 124);
    ctx.fillStyle = TFT_GREEN;
    ctx.textAlign = 'right';
    ctx.fillText("[C] Refresh", 236, 124);

  } else if (g_lcd_page === 4) {
    // ==================== PAGE 4: WEATHER & MICROCLIMATE ====================
    drawLcdHeader("METEO • 857m", "[P4/5]");

    ctx.font = '700 13px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillStyle = TFT_CYAN;
    ctx.fillText(`Temp: ${Number(g_data.wx_temp).toFixed(1)} C`, 4, 36);

    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText(`${Math.round(g_data.wx_solar_wm2)}W/m2`, 130, 36);

    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.fillText(`Cloud:${g_data.wx_cloud_pct}% Rain:${Number(g_data.wx_rain_mm).toFixed(1)}`, 4, 56);

    ctx.fillStyle = TFT_WHITE;
    ctx.fillText(`Hum:${g_data.wx_humidity}% Wind:${Number(g_data.wx_wind_kmh).toFixed(1)}`, 4, 76);

    ctx.fillStyle = TFT_GREEN;
    ctx.fillText(`Baro: ${Number(g_data.wx_pressure).toFixed(1)} hPa`, 4, 96);

    // Footer
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 108, CANVAS_WIDTH, 1);
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText("[A] Sync WX", 4, 124);
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next P5", 120, 124);
    ctx.fillStyle = TFT_GREEN;
    ctx.textAlign = 'right';
    ctx.fillText("[C] Refresh", 236, 124);

  } else if (g_lcd_page === 5) {
    // ==================== PAGE 5: DALLAS 1-WIRE TEMPERATURES ====================
    drawLcdHeader("TEMPERATURE • 857m", "[P5/5]");

    ctx.font = '700 9px "JetBrains Mono", monospace';
    ctx.textAlign = 'left';
    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText("PROBE 1 (STUBLI)", 4, 30);

    ctx.fillStyle = TFT_GREEN;
    ctx.font = '900 28px "JetBrains Mono", monospace';
    const t1 = (g_data.temp_dallas1 > -50) ? Number(g_data.temp_dallas1).toFixed(1) + ' C' : '--.- C';
    ctx.fillText(t1, 4, 60);

    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.font = '700 9px "JetBrains Mono", monospace';
    ctx.fillText("ID: 28AA4567000000FF • DS18B20", 4, 76);

    ctx.fillStyle = TFT_CYAN;
    ctx.font = '700 13px "JetBrains Mono", monospace';
    ctx.fillText(`PLC Board: ${Number(g_data.temp_plc).toFixed(1)} C`, 4, 96);

    // Footer
    ctx.fillStyle = TFT_DARKGREY;
    ctx.fillRect(0, 108, CANVAS_WIDTH, 1);
    ctx.font = '800 10px "JetBrains Mono", monospace';
    ctx.fillStyle = TFT_YELLOW;
    ctx.fillText("[A] Scan", 4, 124);
    ctx.fillStyle = TFT_LIGHTGREY;
    ctx.textAlign = 'center';
    ctx.fillText("[B] Next P0", 120, 124);
    ctx.fillStyle = TFT_GREEN;
    ctx.textAlign = 'right';
    ctx.fillText("[C] Refresh", 236, 124);
  }

  updateHardwareControlsUI();
}

function updateHardwareControlsUI() {
  // Update WS2812 RGB LED indicator
  const ledPip = document.getElementById('ws2812Led');
  if (ledPip) {
    let color = '#00dcff'; // Standby petrol
    let shadow = '0 0 12px #00dcff';
    if (g_data.solar_power > 0) {
      color = '#ffd400';
      shadow = '0 0 14px #ffd400';
    } else if (g_data.charge_state === 5) {
      color = '#00e676';
      shadow = '0 0 14px #00e676';
    } else if (g_data.charge_state === 4) {
      color = '#00f5ff';
      shadow = '0 0 14px #00f5ff';
    } else if (g_data.charge_state === 3) {
      color = '#a855f7';
      shadow = '0 0 14px #a855f7';
    }
    ledPip.style.backgroundColor = color;
    ledPip.style.boxShadow = shadow;
  }

  // Update quick pills
  for (let i = 0; i < 6; i++) {
    const pill = document.getElementById(`pillP${i}`);
    if (pill) {
      if (!g_inControlMenu && i === g_lcd_page) pill.classList.add('active');
      else pill.classList.remove('active');
    }
  }
  const pillMenu = document.getElementById('pillMenu');
  if (pillMenu) {
    if (g_inControlMenu) pillMenu.classList.add('active');
    else pillMenu.classList.remove('active');
  }

  // Update button sub-labels
  const subA = document.getElementById('subLabelA');
  if (subA) {
    if (g_inControlMenu) {
      subA.textContent = "[A] UP ▲";
    } else if (g_lcd_page === 0) {
      subA.textContent = "[A] CONTROL MENU";
    } else if (g_lcd_page === 1) {
      subA.textContent = g_relay1_inverter ? "[A] 230V INVERTER: ON" : "[A] 230V INVERTER: OFF";
    } else if (g_lcd_page === 2) {
      subA.textContent = "[A] WI-FI MENU";
    } else if (g_lcd_page === 3) {
      subA.textContent = "[A] PING TEST";
    } else if (g_lcd_page === 4) {
      subA.textContent = "[A] WX SYNC";
    } else if (g_lcd_page === 5) {
      subA.textContent = "[A] SCAN 1-WIRE";
    }
  }

  const subB = document.getElementById('subLabelB');
  if (subB) {
    if (g_inControlMenu) {
      subB.textContent = "[B] SELECT ↵";
    } else {
      subB.textContent = `[B] NEXT SCREEN (${g_lcd_page}/5)`;
    }
  }

  const subC = document.getElementById('subLabelC');
  if (subC) {
    if (g_inControlMenu) {
      subC.textContent = "[C] DOWN ▼";
    } else if (g_lcd_page === 0) {
      subC.textContent = g_autarkyMode ? "[C] AUTARKIE: ON" : "[C] AUTARKIE: OFF (HOME)";
    } else if (g_lcd_page === 1) {
      subC.textContent = "[C] CONTROL MENU";
    } else {
      subC.textContent = "[C] CLOUD REFRESH";
    }
  }

  updateTerminalStatusBlocks();
}

function updateTerminalStatusBlocks() {
  const v = Number(g_data.battery_voltage || 0);
  const w = Math.round(Number(g_data.solar_power || 0));

  const termVin = document.getElementById('termVin');
  const termVinVal = document.getElementById('termVinVal');
  if (termVin && termVinVal) {
    termVinVal.textContent = w > 0 ? `${v.toFixed(2)}V • ${w}W` : `${v.toFixed(2)}V`;
    const cls = v >= 12.6 ? 'term-on' : (v >= 11.8 ? 'term-on-amber' : 'term-danger');
    termVin.className = `terminal-block ${cls}`;
  }

  const termR1 = document.getElementById('termR1');
  const termR1Val = document.getElementById('termR1Val');
  if (termR1 && termR1Val) {
    termR1Val.textContent = g_relay1_inverter ? '● ON (230V)' : '○ OFF';
    termR1.className = `terminal-block terminal-btn ${g_relay1_inverter ? 'term-on' : 'term-off'}`;
  }

  const termR2 = document.getElementById('termR2');
  const termR2Val = document.getElementById('termR2Val');
  if (termR2 && termR2Val) {
    termR2Val.textContent = g_led_strip_on ? '● ON' : '○ OFF';
    termR2.className = `terminal-block terminal-btn ${g_led_strip_on ? 'term-on-amber' : 'term-off'}`;
  }

  const termR3 = document.getElementById('termR3');
  const termR3Val = document.getElementById('termR3Val');
  if (termR3 && termR3Val) {
    if (g_relay3_net_on) {
      const loadA = Number(g_data.external_load || 0);
      termR3Val.textContent = loadA > 0.01 ? `● ON • ${(loadA * v).toFixed(1)}W` : '● ON';
      termR3.className = 'terminal-block terminal-btn term-on-cyan';
    } else {
      termR3Val.textContent = '○ OFF (SLEEP)';
      termR3.className = 'terminal-block terminal-btn term-danger';
    }
  }
}

window.toggleTerminalRelay = function(relayNum) {
  if (relayNum === 1) {
    const next = !g_relay1_inverter;
    sendHardwareCmd(
      { action: 'inverter', state: next },
      `inverter=${next ? 1 : 0}`,
      `Inverter (R1) ${next ? 'ON' : 'OFF'}`
    );
    g_relay1_inverter = next;
    playTone(next ? 1800 : 900, next ? 60 : 80);
    setLcdActivity(next ? 'INV: ON' : 'INV: OFF', next ? TFT_GREEN : TFT_RED);
  } else if (relayNum === 2) {
    const next = !g_led_strip_on;
    sendHardwareCmd(
      { action: 'strip', state: next },
      `strip=${next ? 'on' : 'off'}`,
      `LED Strip (R2) ${next ? 'ON' : 'OFF'}`
    );
    g_led_strip_on = next;
    playTone(next ? 2000 : 1000, next ? 60 : 80);
    setLcdActivity(next ? 'STRIP: ON' : 'STRIP: OFF', next ? TFT_YELLOW : TFT_DARKGREY);
  } else if (relayNum === 3) {
    const ok = confirm(
      '12V Wi-Fi & 5G PoE Router (Relais 3 NC) für 4 Sekunden neu starten?\n(Dauerhaftes Remote-OFF ist als Aussperr-Schutz gesperrt.)'
    );
    if (!ok) return;
    sendHardwareCmd(
      { action: 'net', state: 'reset' },
      'net=reset',
      'Net Reset (4s)'
    );
    playTone(1800, 80);
    setLcdActivity('NET RESET', TFT_ORANGE);
  }
  renderLcdDashboard();
};

// ==================== BUTTON ACTIONS (A, B, C) ====================
function handleButtonA() {
  const btnEl = document.getElementById('btnA');
  if (btnEl) btnEl.classList.add('pressed');
  setTimeout(() => { if (btnEl) btnEl.classList.remove('pressed'); }, 140);

  if (g_inControlMenu) {
    g_menuSelected = (g_menuSelected - 1 + 6) % 6;
    playTone(1800, 30);
    renderLcdDashboard();
    return;
  }

  if (g_lcd_page === 0) {
    openControlMenu();
    return;
  } else if (g_lcd_page === 1) {
    const next = !g_relay1_inverter;
    sendHardwareCmd(
      { action: 'inverter', state: next },
      `inverter=${next ? 1 : 0}`,
      `Inverter (R1) ${next ? 'ON' : 'OFF'}`
    );
    g_relay1_inverter = next;
    if (g_relay1_inverter) {
      playTone(1800, 60);
      setLcdActivity("INV: ON", TFT_GREEN);
    } else {
      playTone(900, 80);
      setLcdActivity("INV: OFF", TFT_RED);
    }
  } else if (g_lcd_page === 2) {
    playTone(1600, 60);
    setLcdActivity("WIFI MENU", TFT_YELLOW);
  } else if (g_lcd_page === 3) {
    playTone(2000, 60);
    setLcdActivity("PING TEST", TFT_YELLOW);
  } else if (g_lcd_page === 4) {
    playTone(2200, 60);
    setLcdActivity("WX SYNC", TFT_CYAN);
  } else if (g_lcd_page === 5) {
    playTone(2400, 60);
    setLcdActivity("SCAN 1WIRE", TFT_YELLOW);
  }
  renderLcdDashboard();
}

function handleButtonB() {
  const btnEl = document.getElementById('btnB');
  if (btnEl) btnEl.classList.add('pressed');
  setTimeout(() => { if (btnEl) btnEl.classList.remove('pressed'); }, 140);

  if (g_inControlMenu) {
    playTone(2000, 60);
    executeMenuSelection();
    renderLcdDashboard();
    return;
  }

  g_lcd_page = (g_lcd_page + 1) % 6;
  playTone(1400, 40);

  const act = (g_lcd_page === 0) ? "COCONUT" : `PAGE ${g_lcd_page}/5`;
  setLcdActivity(act, TFT_CYAN);
}

function handleButtonC() {
  const btnEl = document.getElementById('btnC');
  if (btnEl) btnEl.classList.add('pressed');
  setTimeout(() => { if (btnEl) btnEl.classList.remove('pressed'); }, 140);

  if (g_inControlMenu) {
    g_menuSelected = (g_menuSelected + 1) % 6;
    playTone(1400, 30);
    renderLcdDashboard();
    return;
  }

  if (g_lcd_page === 0) {
    const next = !g_autarkyMode;
    sendHardwareCmd(
      { action: 'autarky', state: next },
      `autarky=${next ? 1 : 0}`,
      `Autarkie 2.0 ${next ? 'ON' : 'OFF'}`
    );
    g_autarkyMode = next;
    g_autarkyTier = next ? 1 : 0;
    g_autarkyTierStr = next ? 'LIVE_24_7' : 'MANUAL';
    if (next) {
      playTone(1000, 80);
      setLcdActivity("AUTO: ON", TFT_GREEN);
    } else {
      playTone(1800, 60);
      setLcdActivity("AUTO: OFF", TFT_CYAN);
    }
  } else if (g_lcd_page === 1) {
    openControlMenu();
    return;
  } else {
    playTone(1500, 50);
    setLcdActivity("REFRESH...", TFT_GREEN);
    loadSupabaseLatest();
  }
  renderLcdDashboard();
}

function switchToPage(pageIdx) {
  g_inControlMenu = false;
  g_lcd_page = pageIdx % 6;
  playTone(1400, 40);
  const act = (g_lcd_page === 0) ? "COCONUT" : `PAGE ${g_lcd_page}/5`;
  setLcdActivity(act, TFT_CYAN);
}

function toggleSound() {
  soundEnabled = !soundEnabled;
  const btn = document.getElementById('btnSound');
  if (btn) {
    btn.textContent = soundEnabled ? '🔊 BUZZER: ON' : '🔇 BUZZER: OFF';
  }
  if (soundEnabled) playTone(1800, 50);
}

// Keyboard shortcuts: A, B, C, Arrows, M (Menu), Esc (Close Menu), 0-5
window.addEventListener('keydown', (e) => {
  if (e.target.tagName === 'INPUT') return;
  const k = e.key.toLowerCase();

  if (g_inControlMenu) {
    if (k === 'escape') {
      e.preventDefault();
      closeControlMenu();
    } else if (k === 'a' || e.key === 'ArrowUp') {
      e.preventDefault();
      handleButtonA();
    } else if (k === 'c' || e.key === 'ArrowDown') {
      e.preventDefault();
      handleButtonC();
    } else if (k === 'b' || e.key === 'Enter' || e.key === ' ') {
      e.preventDefault();
      handleButtonB();
    }
    return;
  }

  if (k === 'm') {
    e.preventDefault();
    toggleControlMenu();
  } else if (k === 'a' || e.key === 'ArrowLeft') {
    e.preventDefault();
    handleButtonA();
  } else if (k === 'b' || e.key === 'ArrowDown' || e.key === ' ') {
    e.preventDefault();
    handleButtonB();
  } else if (k === 'c' || e.key === 'ArrowRight') {
    e.preventDefault();
    handleButtonC();
  } else if (k >= '0' && k <= '5') {
    switchToPage(parseInt(k, 10));
  }
});

// ==================== HIVEMQ LIVE MQTT CONTROL ====================
const MQTT_BROKER_URL = 'wss://broker.hivemq.com:8884/mqtt';
const MQTT_TOPIC_TELEMETRY = 'randelab/solar/telemetry';
const MQTT_TOPIC_ACK = 'randelab/solar/ack';
const MQTT_TOPIC_CMD = 'randelab/solar/cmd';

function setCmdStatus(text) {
  const el = document.getElementById('cmdStatusInfo');
  if (el) el.textContent = text;
}

function updateMqttStatusUI() {
  const badge = document.getElementById('mqttStatusBadge');
  if (!badge) return;
  const espAlive = g_lastMqttRxMs > 0 && (Date.now() - g_lastMqttRxMs < 45000);
  if (!g_mqttBrokerConnected) {
    badge.className = 'mqtt-badge mqtt-offline';
    badge.textContent = '🔴 MQTT: Offline';
  } else if (espAlive) {
    badge.className = 'mqtt-badge mqtt-live';
    badge.textContent = '🟢 LIVE MQTT (ESP32)';
  } else {
    badge.className = 'mqtt-badge mqtt-broker';
    badge.textContent = '🟡 MQTT Broker OK (ESP?)';
  }
}

function initMQTT() {
  if (typeof mqtt === 'undefined') {
    console.warn('[Mini MQTT] mqtt.js library not loaded.');
    updateMqttStatusUI();
    return;
  }
  try {
    const clientId = 'RandeSolar-Mini-' + Math.random().toString(16).substring(2, 8);
    mqttClient = mqtt.connect(MQTT_BROKER_URL, {
      clientId,
      clean: true,
      connectTimeout: 5000,
      reconnectPeriod: 3000
    });

    mqttClient.on('connect', () => {
      g_mqttBrokerConnected = true;
      updateMqttStatusUI();
      mqttClient.subscribe(MQTT_TOPIC_TELEMETRY);
      mqttClient.subscribe(MQTT_TOPIC_ACK);
    });

    mqttClient.on('close', () => {
      g_mqttBrokerConnected = false;
      updateMqttStatusUI();
    });

    mqttClient.on('offline', () => {
      g_mqttBrokerConnected = false;
      updateMqttStatusUI();
    });

    mqttClient.on('error', (err) => {
      console.warn('[Mini MQTT] error:', err);
      g_mqttBrokerConnected = false;
      updateMqttStatusUI();
    });

    mqttClient.on('message', (topic, message) => {
      try {
        const payload = JSON.parse(message.toString());
        g_lastMqttRxMs = Date.now();
        g_mqttConnected = true;

        if (topic === MQTT_TOPIC_ACK) {
          if (g_pendingAckTimer) {
            clearTimeout(g_pendingAckTimer);
            g_pendingAckTimer = null;
          }
          if (payload.status === 'blocked') {
            playTone(320, 140);
            setLcdActivity('LOCKED', TFT_ORANGE);
            setCmdStatus('🛡️ Gesperrt: Remote-OFF deaktiviert');
            updateMqttStatusUI();
            renderLcdDashboard();
            return;
          }
          if (payload.autarky_mode !== undefined && payload.autarky_mode !== null) {
            g_autarkyMode = Boolean(payload.autarky_mode);
          }
          if (payload.autarky_tier !== undefined && payload.autarky_tier !== null) {
            g_autarkyTier = Number(payload.autarky_tier);
          }
          if (payload.autarky_tier_str !== undefined && payload.autarky_tier_str !== null) {
            g_autarkyTierStr = String(payload.autarky_tier_str);
          }
          if (payload.relay3_net !== undefined && payload.relay3_net !== null) {
            g_relay3_net_on = Boolean(payload.relay3_net);
          }
          if (payload.inverter_on !== undefined && payload.inverter_on !== null) {
            g_relay1_inverter = Boolean(payload.inverter_on);
          }
          if (payload.led_strip !== undefined && payload.led_strip !== null) {
            g_led_strip_on = Boolean(payload.led_strip);
          }
          playTone(2400, 45);
          setLcdActivity('ACK OK', TFT_GREEN);
          setCmdStatus(`✅ Bestätigt: ${payload.action || 'ok'}`);
          updateMqttStatusUI();
          renderLcdDashboard();
          return;
        }

        if (topic === MQTT_TOPIC_TELEMETRY) {
          g_lastSyncEpochMs = Date.now();
          applyTelemetryRecord(payload, true);
          updateMqttStatusUI();
        }
      } catch (err) {
        console.warn('[Mini MQTT] parse error:', err);
      }
    });
  } catch (e) {
    console.warn('[Mini MQTT] init failed:', e);
    g_mqttBrokerConnected = false;
    updateMqttStatusUI();
  }
}

function sendHardwareCmd(payload, restQuery, label) {
  let sent = false;
  if (mqttClient && mqttClient.connected) {
    mqttClient.publish(MQTT_TOPIC_CMD, JSON.stringify({ ...payload, t: Date.now() }));
    sent = true;
    console.log('[Mini MQTT TX]', payload);
  }
  if (window.location.protocol !== 'https:' && restQuery) {
    const bases = ['', 'http://192.168.1.100', 'http://stamplc.local'];
    bases.forEach((b) => {
      fetch(`${b}/api/relay?${restQuery}`, { method: 'GET', cache: 'no-store' }).catch(() => {});
    });
    sent = true;
  }
  if (!sent) {
    playTone(320, 140);
    setLcdActivity('NO MQTT!', TFT_RED);
    setCmdStatus('❌ Offline — Telegram nutzen');
    return false;
  }

  if (g_pendingAckTimer) clearTimeout(g_pendingAckTimer);
  setCmdStatus(`📡 Gesendet: ${label} (warte auf ACK...)`);
  g_pendingAckTimer = setTimeout(() => {
    setCmdStatus(`⚠️ Kein ACK (${label}) — schläft ESP32?`);
    g_pendingAckTimer = null;
  }, 4500);
  return true;
}

// ==================== SUPABASE LIVE TELEMETRY ====================
const SUPABASE_URL = "https://pakfuetvwpffwfrrxshz.supabase.co";
const SUPABASE_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InBha2Z1ZXR2d3BmZndmcnJ4c2h6Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3OTIwODkwNjIsImV4cCI6MjEwNzY2NTA2Mn0.J4HDEP28BF0fRkmfYqeeaM1urn29lYNUz9k4kQjXWhU";

async function loadSupabaseLatest() {
  try {
    const url = `${SUPABASE_URL}/rest/v1/solar_telemetry?select=*&order=created_at.desc&limit=1`;
    const res = await fetch(url, {
      headers: {
        'apikey': SUPABASE_KEY,
        'Authorization': `Bearer ${SUPABASE_KEY}`
      }
    });

    if (res.ok) {
      const rows = await res.json();
      if (rows && rows.length > 0) {
        applyTelemetryRecord(rows[0], false);
      }
    }
  } catch (err) {
    console.warn('[Mini 📡] Supabase fetch error:', err);
  }
}

function applyTelemetryRecord(row, isLiveMqtt = false) {
  if (!row) return;

  if (!isLiveMqtt && row.created_at) {
    g_lastSyncEpochMs = new Date(row.created_at).getTime();
  }

  if (row.solar_power !== undefined && row.solar_power !== null) g_data.solar_power = Number(row.solar_power);
  if (row.battery_voltage !== undefined && row.battery_voltage !== null) g_data.battery_voltage = Number(row.battery_voltage);
  if (row.battery_current !== undefined && row.battery_current !== null) g_data.battery_current = Number(row.battery_current);
  if (row.yield_today_wh !== undefined && row.yield_today_wh !== null) g_data.yield_today_wh = Number(row.yield_today_wh);
  if (row.external_load !== undefined && row.external_load !== null) g_data.external_load = Number(row.external_load);
  if (row.charge_state !== undefined && row.charge_state !== null) g_data.charge_state = Number(row.charge_state);
  if (row.ble_rssi !== undefined && row.ble_rssi !== null) {
    if (isLiveMqtt || g_lastMqttRxMs === 0) g_data.rssi = Number(row.ble_rssi);
  }

  // Only let Supabase overwrite live fields if no recent MQTT packet arrived
  const mqttFresh = g_lastMqttRxMs > 0 && (Date.now() - g_lastMqttRxMs < 45000);
  if (isLiveMqtt || !mqttFresh) {
    if (row.relay1_inverter !== undefined && row.relay1_inverter !== null) g_relay1_inverter = Boolean(row.relay1_inverter);
    if (row.led_strip !== undefined && row.led_strip !== null) g_led_strip_on = Boolean(row.led_strip);
    if (row.relay3_net !== undefined && row.relay3_net !== null) g_relay3_net_on = Boolean(row.relay3_net);
    if (row.autarky_mode !== undefined && row.autarky_mode !== null) g_autarkyMode = Boolean(row.autarky_mode);
    if (row.autarky_tier !== undefined && row.autarky_tier !== null) g_autarkyTier = Number(row.autarky_tier);
    if (row.autarky_tier_str !== undefined && row.autarky_tier_str !== null) g_autarkyTierStr = String(row.autarky_tier_str);
    if (row.solar_day_active !== undefined && row.solar_day_active !== null) g_solarDayActive = Boolean(row.solar_day_active);
  }

  if (row.buffered_records !== undefined && row.buffered_records !== null) g_data.buffered_records = Number(row.buffered_records);
  if (row.ip !== undefined && row.ip !== null) g_data.ip = String(row.ip);
  if (row.gw_ping_ms !== undefined && row.gw_ping_ms !== null) g_data.gw_ping_ms = Number(row.gw_ping_ms);

  if (row.cell_operator) g_data.cell_operator = row.cell_operator;
  if (row.cell_mode) g_data.cell_mode = row.cell_mode;
  if (row.cell_band) g_data.cell_band = row.cell_band;
  if (row.cell_rsrp !== undefined && row.cell_rsrp !== null) g_data.cell_rsrp = Number(row.cell_rsrp);
  if (row.cell_sinr !== undefined && row.cell_sinr !== null) g_data.cell_sinr = Number(row.cell_sinr);
  if (row.cell_temp !== undefined && row.cell_temp !== null) g_data.cell_temp = Number(row.cell_temp);
  if (row.cell_down_mbps !== undefined && row.cell_down_mbps !== null) g_data.cell_down_mbps = Number(row.cell_down_mbps);
  if (row.cell_up_mbps !== undefined && row.cell_up_mbps !== null) g_data.cell_up_mbps = Number(row.cell_up_mbps);

  if (row.wx_temp !== undefined && row.wx_temp !== null) g_data.wx_temp = Number(row.wx_temp);
  if (row.wx_solar_wm2 !== undefined && row.wx_solar_wm2 !== null) g_data.wx_solar_wm2 = Number(row.wx_solar_wm2);
  if (row.wx_cloud_pct !== undefined && row.wx_cloud_pct !== null) g_data.wx_cloud_pct = Number(row.wx_cloud_pct);
  if (row.wx_rain_mm !== undefined && row.wx_rain_mm !== null) g_data.wx_rain_mm = Number(row.wx_rain_mm);
  if (row.wx_wind_kmh !== undefined && row.wx_wind_kmh !== null) g_data.wx_wind_kmh = Number(row.wx_wind_kmh);
  if (row.wx_humidity !== undefined && row.wx_humidity !== null) g_data.wx_humidity = Number(row.wx_humidity);
  if (row.wx_pressure !== undefined && row.wx_pressure !== null) g_data.wx_pressure = Number(row.wx_pressure);

  if (row.temp_dallas1 !== undefined && row.temp_dallas1 !== null) g_data.temp_dallas1 = Number(row.temp_dallas1);
  if (row.temp_dallas2 !== undefined && row.temp_dallas2 !== null) g_data.temp_dallas2 = Number(row.temp_dallas2);
  if (row.temp_plc !== undefined && row.temp_plc !== null) g_data.temp_plc = Number(row.temp_plc);

  updateStatusFooter();
  renderLcdDashboard();
}

function updateStatusFooter() {
  const syncLabel = document.getElementById('lastSyncInfo');
  if (syncLabel) {
    const elapsedSec = Math.max(0, Math.floor((Date.now() - g_lastSyncEpochMs) / 1000));
    if (elapsedSec < 60) syncLabel.textContent = `Vor ${elapsedSec}s`;
    else syncLabel.textContent = `Vor ${Math.floor(elapsedSec / 60)} Min.`;
  }
}

// 1-second display timer tick for status badges & sync countdown
setInterval(() => {
  updateStatusFooter();
  updateMqttStatusUI();
  renderLcdDashboard();
}, 1000);

// Startup
window.addEventListener('DOMContentLoaded', () => {
  initDisplay();
  initMQTT();
  loadSupabaseLatest();
  setInterval(loadSupabaseLatest, 60000); // Poll Supabase every 60s
});
