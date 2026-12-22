(() => {
  const STORAGE_KEY = 'bambu_cloud_monitor_cfg_v1';
  const SPEED_NAMES = { 1: 'Silent', 2: 'Standard', 3: 'Sport', 4: 'Ludicrous' };

  let mqttClient = null;
  let activeConfig = null;
  let lastMessageAt = 0;

  const $ = (id) => document.getElementById(id);

  function pill(text, tone = 'muted') {
    const tones = {
      green: 'bg-emerald-500/10 text-emerald-400 border-emerald-500/20',
      amber: 'bg-amber-500/10 text-amber-400 border-amber-500/20',
      blue: 'bg-blue-500/10 text-blue-400 border-blue-500/25',
      red: 'bg-red-500/10 text-red-400 border-red-500/25',
      muted: 'bg-tile text-zinc-400 border-line',
    };
    const span = document.createElement('span');
    span.className = `inline-block px-1.5 py-0.5 rounded text-[11px] font-medium font-mono whitespace-nowrap border ${tones[tone] || tones.muted}`;
    span.textContent = text;
    return span;
  }

  function setPill(elId, text, tone) {
    const el = $(elId);
    if (!el) return;
    el.textContent = '';
    el.appendChild(pill(text, tone));
  }

  function setHeaderBadge(text, tone) {
    const badge = $('live-badge');
    const dot = $('live-dot');
    const label = $('live-text');
    const map = {
      green: ['bg-emerald-500/10 text-emerald-400 border-emerald-500/20', 'bg-emerald-400'],
      amber: ['bg-amber-500/10 text-amber-400 border-amber-500/20', 'bg-amber-400'],
      red: ['bg-red-500/10 text-red-400 border-red-500/25', 'bg-red-400'],
    };
    const [badgeCls, dotCls] = map[tone] || map.amber;
    badge.className = `inline-flex items-center gap-1.5 text-[11px] font-medium px-2 py-0.5 rounded-md border ${badgeCls}`;
    dot.className = `w-1.5 h-1.5 rounded-full ${dotCls}`;
    label.textContent = text;
  }

  function showToast(msg) {
    const t = $('toast');
    t.textContent = msg;
    t.classList.remove('opacity-0');
    t.classList.add('opacity-100');
    clearTimeout(showToast._timer);
    showToast._timer = setTimeout(() => {
      t.classList.remove('opacity-100');
      t.classList.add('opacity-0');
    }, 2200);
  }

  function formatDuration(totalSec) {
    if (totalSec <= 0) return '0m';
    const mins = Math.ceil(totalSec / 60);
    const d = Math.floor(mins / 1440);
    const h = Math.floor((mins % 1440) / 60);
    const m = mins % 60;
    if (d > 0) return `${d}d ${h}h ${m}m`;
    if (h > 0) return `${h}h ${m}m`;
    return `${m}m`;
  }

  function formatEta(etaDate) {
    const now = new Date();
    const timeStr = etaDate.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit', hour12: true });
    const startToday = new Date(now.getFullYear(), now.getMonth(), now.getDate());
    const startEta = new Date(etaDate.getFullYear(), etaDate.getMonth(), etaDate.getDate());
    const dayDiff = Math.round((startEta - startToday) / 86400000);
    let dayLabel = 'Today';
    if (dayDiff === 1) dayLabel = 'Tomorrow';
    else if (dayDiff > 1) dayLabel = etaDate.toLocaleDateString([], { weekday: 'short', month: 'short', day: 'numeric' });
    return { timeStr, dayLabel };
  }

  function stateTone(state) {
    if (state === 'RUNNING' || state === 'FINISH') return 'green';
    if (state === 'PREPARE') return 'blue';
    if (state === 'PAUSE') return 'amber';
    if (state === 'FAILED') return 'red';
    return 'muted';
  }

  function renderStatus(d) {
    lastMessageAt = Date.now();
    $('last-update').textContent = 'Just now';

    const shownLayer = d.layer >= 0 ? d.layer : 0;
    $('layer-text').textContent = `Layer ${shownLayer} / ${d.total_layers || 0}`;
    const state = d.state || 'IDLE';
    setPill('state-pill', state === 'PAUSE' ? 'PAUSED' : state, stateTone(state));

    // Alert / Pause Reason banner
    const alertCard = $('alert-card');
    if (d.alert_active && d.alert_reason) {
      const isErr = d.alert_level === 'error';
      alertCard.className = isErr
        ? 'rounded-xl border p-4 bg-red-500/10 border-red-500/30'
        : 'rounded-xl border p-4 bg-amber-500/10 border-amber-500/30';
      const titleEl = $('alert-title');
      titleEl.className = `text-[12px] font-semibold uppercase tracking-wider ${isErr ? 'text-red-400' : 'text-amber-400'}`;
      titleEl.textContent = isErr ? 'Printer Error' : (state === 'PAUSE' ? 'Pause Reason' : 'Printer Warning');
      setPill('alert-badge', d.alert_code || (isErr ? 'ERROR' : 'PAUSED'), isErr ? 'red' : 'amber');
      $('alert-msg').textContent = d.alert_reason;
    } else {
      alertCard.className = 'hidden rounded-xl border p-4';
      $('alert-msg').textContent = '';
      $('alert-badge').textContent = '';
    }

    // Job title & stage
    $('job-name').textContent = d.subtask && d.subtask.length > 0
      ? d.subtask
      : (d.mqtt ? 'Printer Ready (No Active File)' : 'Connecting to Printer...');
    $('printer-meta').textContent = d.stage_label && d.stage_label.length > 0
      ? `Cloud MQTT • ${d.stage_label}`
      : 'Cloud MQTT Monitor';

    // Filament & speed chips
    const filChip = $('filament-chip');
    if (d.filament_type && d.filament_type.length > 0) {
      filChip.classList.remove('hidden');
      filChip.classList.add('inline-flex');
      const dot = $('filament-dot');
      if (d.filament_color) {
        dot.style.background = d.filament_color;
        dot.style.display = 'inline-block';
      } else {
        dot.style.display = 'none';
      }
      $('filament-text').textContent = d.filament_source
        ? `${d.filament_type} • ${d.filament_source}`
        : d.filament_type;
    } else {
      filChip.classList.add('hidden');
      filChip.classList.remove('inline-flex');
    }
    const spdName = SPEED_NAMES[d.speed_lvl] || 'Standard';
    $('speed-chip').textContent = `${spdName} ${d.speed_mag || 100}%`;

    // Progress %
    let pct = 0;
    if (d.has_mc_percent) {
      pct = d.mc_percent;
      $('progress-src').textContent = 'Bambu Print Progress';
    } else if (d.total_layers > 0 && d.layer >= 0) {
      pct = Math.min(100, Math.round((d.layer / d.total_layers) * 100));
      $('progress-src').textContent = 'Layer Progress';
    }
    $('pct-text').textContent = `${pct}%`;
    $('bar').style.width = `${pct}%`;

    // Remaining time & ETA
    if (state === 'FINISH') {
      $('rem-time').textContent = '0m';
      $('rem-sub').textContent = 'Print complete';
      $('eta-time').textContent = 'Done';
      $('eta-day').textContent = 'Finished';
    } else if ((state === 'RUNNING' || state === 'PREPARE' || state === 'PAUSE') && d.has_remaining && d.remaining_min > 0) {
      const ageSec = state === 'RUNNING' ? Math.floor((d.remaining_age_ms || 0) / 1000) : 0;
      const remSec = Math.max(0, d.remaining_min * 60 - ageSec);
      $('rem-time').textContent = formatDuration(remSec);
      $('rem-sub').textContent = state === 'PAUSE' ? 'Paused' : `~${d.remaining_min} min reported`;

      if (state === 'PAUSE') {
        $('eta-time').textContent = 'Paused';
        $('eta-day').textContent = 'Resumes on print';
      } else {
        const eta = formatEta(new Date(Date.now() + remSec * 1000));
        $('eta-time').textContent = eta.timeStr;
        $('eta-day').textContent = eta.dayLabel;
      }
    } else if (state === 'PREPARE') {
      $('rem-time').textContent = '...';
      $('rem-sub').textContent = 'Preparing print';
      $('eta-time').textContent = '--';
      $('eta-day').textContent = 'Calculating';
    } else {
      $('rem-time').textContent = '--';
      $('rem-sub').textContent = 'No active job';
      $('eta-time').textContent = '--';
      $('eta-day').textContent = 'Local clock';
    }

    // Temperatures & cooling fan
    if (d.has_telemetry) {
      const nozzleEl = $('nozzle-temp');
      nozzleEl.textContent = '';
      nozzleEl.append(`${Math.round(d.nozzle_temp)}° `);
      const nTgt = document.createElement('span');
      nTgt.className = 'text-[11.5px] font-normal text-zinc-500';
      nTgt.textContent = `/ ${Math.round(d.nozzle_target)}°C`;
      nozzleEl.appendChild(nTgt);

      const bedEl = $('bed-temp');
      bedEl.textContent = '';
      bedEl.append(`${Math.round(d.bed_temp)}° `);
      const bTgt = document.createElement('span');
      bTgt.className = 'text-[11.5px] font-normal text-zinc-500';
      bTgt.textContent = `/ ${Math.round(d.bed_target)}°C`;
      bedEl.appendChild(bTgt);

      $('part-fan').textContent = `${d.part_fan !== undefined ? d.part_fan : 0}%`;

      if (d.has_chamber) {
        $('chamber-tile').classList.remove('hidden');
        $('chamber-temp').textContent = `${Math.round(d.chamber_temp)}°C`;
      } else {
        $('chamber-tile').classList.add('hidden');
      }
    }

    // Printer MQTT & Wi-Fi RSSI
    setPill('mqtt-status', d.mqtt ? 'CONNECTED' : 'CONNECTING', d.mqtt ? 'green' : 'amber');
    if (typeof d.wifi_rssi === 'number' && d.wifi_rssi < 0) {
      const rssi = d.wifi_rssi;
      const cls = rssi >= -67 ? 'green' : (rssi >= -78 ? 'amber' : 'red');
      const qual = rssi >= -67 ? 'Good' : (rssi >= -78 ? 'Fair' : 'Weak');
      setPill('wifi-rssi', `${qual} (${rssi} dBm)`, cls);
    } else {
      setPill('wifi-rssi', '--', 'muted');
    }

    // ESP32 system metrics
    $('esp-ip').textContent = d.esp_ip || '--';
    if (d.heap_total > 0) {
      const usedKb = Math.round(d.heap_used / 1024);
      const totalKb = Math.round(d.heap_total / 1024);
      const pctMem = Math.round((d.heap_used / d.heap_total) * 100);
      $('mem-usage').textContent = `${usedKb} / ${totalKb} KB (${pctMem}%)`;
    }
    if (d.flash_total > 0) {
      const usedMb = (d.flash_used / (1024 * 1024)).toFixed(2);
      const totalMb = (d.flash_total / (1024 * 1024)).toFixed(2);
      const pctFlash = Math.round((d.flash_used / d.flash_total) * 100);
      $('flash-usage').textContent = `${usedMb} / ${totalMb} MB (${pctFlash}%)`;
    }
  }

  function connectMqtt(cfg) {
    if (mqttClient) {
      try { mqttClient.end(true); } catch {}
      mqttClient = null;
    }

    activeConfig = cfg;
    const prefix = (cfg.topicPrefix || 'bambu').replace(/^\/+|\/+$/g, '');
    const statusTopic = `${prefix}/${cfg.serial}/status`;
    const availTopic = `${prefix}/${cfg.serial}/availability`;
    const cmdTopic = `${prefix}/${cfg.serial}/cmd`;

    setHeaderBadge('CONNECTING', 'amber');
    setPill('broker-status', 'CONNECTING', 'amber');

    const clientId = `bambu-web-${Math.random().toString(16).slice(2, 10)}`;
    mqttClient = mqtt.connect(cfg.wsUrl, {
      clientId,
      username: cfg.username || undefined,
      password: cfg.password || undefined,
      clean: true,
      reconnectPeriod: 4000,
      connectTimeout: 15000,
    });

    mqttClient.on('connect', () => {
      setHeaderBadge('LIVE', 'green');
      setPill('broker-status', 'CONNECTED', 'green');
      mqttClient.subscribe([statusTopic, availTopic], (err) => {
        if (err) showToast('Subscribe failed');
      });
    });

    mqttClient.on('reconnect', () => {
      setHeaderBadge('RECONNECTING', 'amber');
      setPill('broker-status', 'RECONNECTING', 'amber');
    });

    mqttClient.on('close', () => {
      setHeaderBadge('OFFLINE', 'red');
      setPill('broker-status', 'DISCONNECTED', 'red');
    });

    mqttClient.on('error', (err) => {
      console.error('[MQTT]', err);
      setHeaderBadge('ERROR', 'red');
      setPill('broker-status', 'ERROR', 'red');
    });

    mqttClient.on('message', (topic, payload) => {
      const text = payload.toString();
      if (topic === availTopic) {
        const online = text.trim().toLowerCase() === 'online';
        setPill('esp-online', online ? 'ONLINE' : 'OFFLINE', online ? 'green' : 'red');
        return;
      }
      if (topic === statusTopic) {
        try {
          const data = JSON.parse(text);
          renderStatus(data);
        } catch (e) {
          console.error('[MQTT] Bad JSON payload:', e);
        }
      }
    });

    $('refresh-btn').onclick = () => {
      if (!mqttClient || !mqttClient.connected) {
        showToast('Not connected to BunkerM yet');
        return;
      }
      mqttClient.publish(cmdTopic, 'refresh', (err) => {
        showToast(err ? 'Refresh command failed' : 'Syncing Printer Status...');
      });
    };
  }

  function openSettings(cfg = {}) {
    $('cfg-ws-url').value = cfg.wsUrl || '';
    $('cfg-serial').value = cfg.serial || '';
    $('cfg-prefix').value = cfg.topicPrefix || 'bambu';
    $('cfg-user').value = cfg.username || '';
    $('cfg-pass').value = cfg.password || '';
    $('settings-modal').classList.remove('hidden');
  }

  function closeSettings() {
    $('settings-modal').classList.add('hidden');
  }

  function loadLocalConfig() {
    try {
      const raw = localStorage.getItem(STORAGE_KEY);
      return raw ? JSON.parse(raw) : null;
    } catch {
      return null;
    }
  }

  async function init() {
    $('open-settings-btn').onclick = () => openSettings(activeConfig || loadLocalConfig() || {});
    $('close-settings-btn').onclick = closeSettings;
    $('clear-settings-btn').onclick = () => {
      localStorage.removeItem(STORAGE_KEY);
      showToast('Cleared browser settings');
      openSettings({});
    };

    $('settings-form').onsubmit = (e) => {
      e.preventDefault();
      const cfg = {
        wsUrl: $('cfg-ws-url').value.trim(),
        serial: $('cfg-serial').value.trim(),
        topicPrefix: ($('cfg-prefix').value.trim() || 'bambu').replace(/^\/+|\/+$/g, ''),
        username: $('cfg-user').value.trim(),
        password: $('cfg-pass').value,
      };
      if (!cfg.wsUrl || !cfg.serial) {
        showToast('WebSocket URL and Serial are required');
        return;
      }
      localStorage.setItem(STORAGE_KEY, JSON.stringify(cfg));
      closeSettings();
      connectMqtt(cfg);
    };

    // Update "Last Update" relative age every second
    setInterval(() => {
      if (!lastMessageAt) return;
      const sec = Math.floor((Date.now() - lastMessageAt) / 1000);
      if (sec < 3) $('last-update').textContent = 'Just now';
      else if (sec < 60) $('last-update').textContent = `${sec}s ago`;
      else $('last-update').textContent = `${Math.floor(sec / 60)}m ${sec % 60}s ago`;
    }, 1000);

    // Load connection details strictly from this browser's localStorage (nothing served by Cloudflare)
    const localCfg = loadLocalConfig();
    if (localCfg && localCfg.wsUrl && localCfg.serial && localCfg.username && localCfg.password) {
      connectMqtt(localCfg);
      return;
    }

    // Prompt user to enter all connection details on this device
    setHeaderBadge('LOGIN', 'amber');
    setPill('broker-status', 'SIGN IN REQUIRED', 'amber');
    $('job-name').textContent = 'Enter BunkerM Connection';
    openSettings({
      wsUrl: '',
      topicPrefix: 'bambu',
      serial: '',
      username: '',
      password: '',
    });
  }

  init();
})();
