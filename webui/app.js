/* USBoot Studio — Material Design 2 Frontend Controller (EN/RU, OS-Adaptive RNDIS, Lossless Sparse Resize) */
(() => {
  const {
    topAppBar: { MDCTopAppBar },
    tabBar: { MDCTabBar },
    ripple: { MDCRipple },
    textField: { MDCTextField },
    linearProgress: { MDCLinearProgress },
    dialog: { MDCDialog },
    snackbar: { MDCSnackbar },
  } = mdc;

  new MDCTopAppBar(document.getElementById("app-bar"));
  const tabBar = new MDCTabBar(document.getElementById("main-tab-bar"));
  const progressBar = new MDCLinearProgress(document.getElementById("stream-progress"));
  const createDialog = new MDCDialog(document.getElementById("dialog-create-userdata"));
  const resizeDialog = new MDCDialog(document.getElementById("dialog-resize-userdata"));
  const snackbar = new MDCSnackbar(document.getElementById("app-snackbar"));

  document.querySelectorAll(".mdc-button, .mdc-icon-button").forEach((el) => new MDCRipple(el));
  document.querySelectorAll(".mdc-text-field").forEach((el) => new MDCTextField(el));

  // Localization (EN / RU)
  const dict = window.USBOOT_I18N || { en: {}, ru: {} };
  let lang = localStorage.getItem("usboot-lang") || (navigator.language && navigator.language.toLowerCase().startsWith("ru") ? "ru" : "en");

  function t(key, vars = {}) {
    let str = (dict[lang] && dict[lang][key]) || (dict.en && dict.en[key]) || key;
    for (const [k, v] of Object.entries(vars)) {
      str = str.replaceAll(`{${k}}`, String(v));
    }
    return str;
  }

  function applyTranslations() {
    document.documentElement.lang = lang;
    document.getElementById("lang-label").textContent = lang === "ru" ? "EN" : "RU";
    document.getElementById("btn-refresh-all").title = t("tip_refresh");
    document.getElementById("btn-theme-toggle").title = t("tip_theme");
    document.getElementById("btn-lang-toggle").title = t("tip_lang");

    document.querySelectorAll("[data-i18n]").forEach((el) => {
      el.textContent = t(el.dataset.i18n);
    });
    document.querySelectorAll("[data-i18n-ph]").forEach((el) => {
      el.placeholder = t(el.dataset.i18nPh);
    });
    const shellOut = document.getElementById("shell-output");
    if (!shellOut.dataset.touched) shellOut.textContent = t("shell_ready");
    if (appState) renderState(appState);
    if (lastPhoneStatus) renderPhoneStatus(lastPhoneStatus);
  }

  document.getElementById("btn-lang-toggle").addEventListener("click", () => {
    lang = lang === "en" ? "ru" : "en";
    localStorage.setItem("usboot-lang", lang);
    applyTranslations();
  });

  function toast(msg) {
    snackbar.labelText = msg;
    snackbar.open();
  }

  function fmtSize(bytes) {
    if (!bytes) return "0 B";
    const units = ["B", "KB", "MB", "GB"];
    let idx = 0;
    let val = bytes;
    while (val >= 1024 && idx < units.length - 1) {
      val /= 1024;
      idx++;
    }
    return `${val.toFixed(idx >= 2 ? 2 : 0)} ${units[idx]}`;
  }

  // Dark / Light theme
  const themeBtn = document.getElementById("btn-theme-toggle");
  if (localStorage.getItem("usboot-dark") === "1") {
    document.body.classList.add("dark-theme");
    themeBtn.textContent = "light_mode";
  }
  themeBtn.addEventListener("click", () => {
    const dark = document.body.classList.toggle("dark-theme");
    localStorage.setItem("usboot-dark", dark ? "1" : "0");
    themeBtn.textContent = dark ? "light_mode" : "dark_mode";
  });

  // Tab switching
  const tabKeys = ["dashboard", "logs", "shell", "emmc"];
  tabBar.listen("MDCTabBar:activated", (ev) => {
    const activeKey = tabKeys[ev.detail.index];
    tabKeys.forEach((k) => {
      document.getElementById(`panel-${k}`).classList.toggle("active", k === activeKey);
    });
  });

  // State & OS-adaptive RNDIS command
  let appState = null;
  let lastPhoneStatus = null;
  let selectedOS = "Linux";
  let osUserPicked = false;
  let allLogs = [];
  let activeLogFilter = "all";

  function buildRndisCommand(osName, iface) {
    if (osName === "Windows") {
      const adapter = iface || "Ethernet 2";
      return `netsh interface ip set address name="${adapter}" static 192.168.42.1 255.255.255.0`;
    }
    if (osName === "Darwin") {
      const dev = iface || "en5";
      return `sudo ifconfig ${dev} 192.168.42.1 netmask 255.255.255.0 up`;
    }
    const dev = iface || "usb0";
    return `sudo ip addr replace 192.168.42.1/24 dev ${dev} && sudo ip link set ${dev} up`;
  }

  function updateRndisCmd() {
    const sel = document.getElementById("sel-usb-iface");
    const iface = sel.value || "";
    document.getElementById("rndis-cmd").textContent = buildRndisCommand(selectedOS, iface);
  }

  document.querySelectorAll("[data-os]").forEach((btn) => {
    btn.addEventListener("click", () => {
      osUserPicked = true;
      selectedOS = btn.dataset.os;
      document.querySelectorAll("[data-os]").forEach((b) => b.classList.toggle("active", b === btn));
      updateRndisCmd();
    });
  });
  document.getElementById("sel-usb-iface").addEventListener("change", updateRndisCmd);

  function updateStepper() {
    const hasIface = appState && (appState.usb_ifaces || []).length > 0;
    const isRunning = appState && appState.running;
    const isConn = appState && appState.connected;
    const isOnline = lastPhoneStatus && lastPhoneStatus.online;
    const stepDone = [
      Boolean(hasIface || isConn || isOnline),
      Boolean(hasIface || isConn || isOnline),
      Boolean(isRunning),
      Boolean(isConn || isOnline),
    ];
    stepDone.forEach((done, i) => {
      const box = document.getElementById(`step-box-${i + 1}`);
      const num = document.getElementById(`step-num-${i + 1}`);
      box.classList.toggle("done", done);
      num.textContent = done ? "✓" : String(i + 1);
    });
  }

  function populateSelect(selId, imgs, currentVal) {
    const sel = document.getElementById(selId);
    const names = imgs.map((i) => i.name);
    if (currentVal && !names.includes(currentVal)) names.unshift(currentVal);
    sel.innerHTML = names
      .map((n) => `<option value="${n}" ${n === currentVal ? "selected" : ""}>${n}</option>`)
      .join("");
  }

  function renderTelemetry(stats) {
    document.getElementById("stat-read").textContent = `${((stats.read_bytes || 0) / (1024 * 1024)).toFixed(1)} MB`;
    document.getElementById("stat-write").textContent = `${((stats.write_bytes || 0) / (1024 * 1024)).toFixed(1)} MB`;
    document.getElementById("stat-mbps").textContent = `${Number(stats.mbps || 0).toFixed(2)} MB/s`;
    document.getElementById("stat-disk").textContent = stats.active_disk || "idle";
    document.getElementById("stat-ops").textContent = t("metric_ops", { n: (stats.ops || 0).toLocaleString() });
    progressBar.determinate = true;
    progressBar.progress = Math.min(1, (stats.mbps || 0) / 25);
  }

  function renderState(st) {
    appState = st;
    if (!osUserPicked && st.platform) {
      selectedOS = st.platform;
      document.querySelectorAll("[data-os]").forEach((b) => b.classList.toggle("active", b.dataset.os === selectedOS));
    }

    const dot = document.getElementById("top-status-dot");
    const txt = document.getElementById("top-status-text");
    dot.className = "status-dot" + (st.connected ? " connected" : st.running ? " running" : "");
    txt.textContent = st.connected ? t("status_streaming") : st.running ? t("status_listening") : t("status_idle");

    document.getElementById("btn-stream-start").disabled = st.running;
    document.getElementById("btn-stream-stop").disabled = !st.running;
    document.getElementById("btn-open-resize-userdata").disabled = st.running;
    document.getElementById("stat-client").textContent = st.connected
      ? t("client_connected", { addr: st.client_addr })
      : st.running
      ? t("client_waiting", { port: st.stream_port })
      : t("client_none");

    ["system", "vendor", "userdata", "boot_img"].forEach((key) => {
      populateSelect(`sel-${key}`, st.available_imgs || [], st.config[key]);
      const info = st.images[key];
      const meta = document.getElementById(`meta-${key}`);
      if (!info.exists) {
        meta.textContent = t("part_missing", { path: info.path });
        meta.style.color = "var(--status-err)";
      } else if (key === "userdata" && info.disk_usage && info.disk_usage < info.size * 0.95) {
        meta.textContent = t("part_ready_sparse", { size: fmtSize(info.size), disk: fmtSize(info.disk_usage) });
        meta.style.color = "";
      } else {
        meta.textContent = t("part_ready", { size: fmtSize(info.size) });
        meta.style.color = "";
      }
    });

    const ifaceSel = document.getElementById("sel-usb-iface");
    const prevIface = ifaceSel.value;
    const ifaces = st.usb_ifaces || [];
    if (ifaces.length) {
      ifaceSel.innerHTML = ifaces
        .map((it) => {
          const name = typeof it === "string" ? it : it.name;
          const stLbl = typeof it === "string" ? "" : ` (${it.state})`;
          return `<option value="${name}" ${name === prevIface ? "selected" : ""}>${name}${stLbl}</option>`;
        })
        .join("");
    } else {
      const defName = selectedOS === "Windows" ? "Ethernet 2" : selectedOS === "Darwin" ? "en5" : "usb0";
      ifaceSel.innerHTML = `<option value="${defName}">${t("rndis_none")} (${defName})</option>`;
    }
    updateRndisCmd();

    const backups = st.backups || [];
    document.getElementById("existing-backups").textContent = backups.length
      ? t("backups_saved", { list: backups.map((b) => `${b.name} (${fmtSize(b.size)})`).join(", ") })
      : t("backups_none");

    renderTelemetry(st.stats || {});
    updateStepper();
  }

  function renderPhoneStatus(ph) {
    lastPhoneStatus = ph;
    const badge = document.getElementById("phone-online-badge");
    if (ph.online) {
      badge.textContent = t("badge_online");
      badge.className = "badge badge-ok";
      const i = ph.info || {};
      document.getElementById("pi-device").textContent = i.device || "vince";
      document.getElementById("pi-android").textContent = i.android ? `Android ${i.android} (SDK ${i.sdk})` : "—";
      document.getElementById("pi-boot").textContent =
        i.boot_completed === "1" ? t("boot_completed") : t("boot_in_progress", { state: i.bootanim || "?" });
      document.getElementById("pi-emmc").textContent = i.emmc_name
        ? `${i.emmc_name} (EOL: ${i.emmc_eol || "?"})`
        : "—";
    } else {
      badge.textContent = t("badge_offline");
      badge.className = "badge badge-err";
    }
    updateStepper();
  }

  async function api(url, opts = {}) {
    const res = await fetch(url, {
      headers: { "Content-Type": "application/json" },
      ...opts,
    });
    return res.json();
  }

  async function refreshAll() {
    const [st, fb, ph] = await Promise.all([
      api("/api/state"),
      api("/api/fastboot/devices"),
      api("/api/phone/status"),
    ]);
    renderState(st);
    renderPhoneStatus(ph);

    const fbBox = document.getElementById("fastboot-box");
    fbBox.textContent = fb.ok
      ? fb.devices.length
        ? fb.devices.join("\n")
        : t("fb_none")
      : fb.error || "fastboot unavailable";
  }

  // Start / Stop PC Stream
  document.getElementById("btn-stream-start").addEventListener("click", async () => {
    const payload = {
      system: document.getElementById("sel-system").value,
      vendor: document.getElementById("sel-vendor").value,
      userdata: document.getElementById("sel-userdata").value,
      boot_img: document.getElementById("sel-boot_img").value,
    };
    const res = await api("/api/stream/start", { method: "POST", body: JSON.stringify(payload) });
    if (res.state) renderState(res.state);
    toast(res.message || "OK");
  });

  document.getElementById("btn-stream-stop").addEventListener("click", async () => {
    const res = await api("/api/stream/stop", { method: "POST" });
    if (res.state) renderState(res.state);
    toast(res.message || "OK");
  });

  document.getElementById("btn-fastboot-boot").addEventListener("click", async () => {
    const boot_img = document.getElementById("sel-boot_img").value;
    toast(t("toast_fb_booting", { img: boot_img }));
    const res = await api("/api/fastboot/boot", { method: "POST", body: JSON.stringify({ boot_img }) });
    toast(res.ok ? t("toast_fb_ok", { img: boot_img }) : t("toast_fb_err", { msg: res.message }));
  });

  document.getElementById("btn-copy-rndis").addEventListener("click", () => {
    navigator.clipboard.writeText(document.getElementById("rndis-cmd").textContent);
    toast(t("toast_copied_rndis"));
  });

  document.getElementById("btn-refresh-all").addEventListener("click", () => {
    refreshAll();
    toast(t("toast_refreshed"));
  });

  // Create blank userdata dialog
  document.getElementById("btn-open-create-userdata").addEventListener("click", () => createDialog.open());
  document.getElementById("btn-confirm-create-userdata").addEventListener("click", async () => {
    const filename = document.getElementById("dlg-fname").value.trim() || "userdata.img";
    const size_gb = parseInt(document.getElementById("dlg-size").value, 10) || 16;
    createDialog.close();
    toast(t("toast_creating_ud", { gb: size_gb, name: filename }));
    const res = await api("/api/userdata/create", {
      method: "POST",
      body: JSON.stringify({ filename, size_gb }),
    });
    toast(res.message || "OK");
    refreshAll();
  });

  // Lossless sparse resize userdata dialog
  document.getElementById("btn-open-resize-userdata").addEventListener("click", () => {
    if (appState && appState.images && appState.images.userdata) {
      const u = appState.images.userdata;
      document.getElementById("dlg-resize-current").textContent = t("dlg_resize_now", {
        size: fmtSize(u.size),
        disk: fmtSize(u.disk_usage || u.size),
      });
    }
    resizeDialog.open();
  });

  document.querySelectorAll("[data-preset-gb]").forEach((btn) => {
    btn.addEventListener("click", () => {
      document.querySelectorAll("[data-preset-gb]").forEach((b) => b.classList.remove("active"));
      btn.classList.add("active");
      document.getElementById("dlg-resize-size").value = btn.dataset.presetGb;
    });
  });

  document.getElementById("btn-confirm-resize-userdata").addEventListener("click", async () => {
    const filename = document.getElementById("sel-userdata").value || "userdata.img";
    const size_gb = parseInt(document.getElementById("dlg-resize-size").value, 10) || 32;
    resizeDialog.close();
    toast(t("toast_resizing_ud", { name: filename, gb: size_gb }));
    const res = await api("/api/userdata/resize", {
      method: "POST",
      body: JSON.stringify({ filename, size_gb }),
    });
    toast(res.message || "OK");
    refreshAll();
  });

  // Live logs
  function renderLogs() {
    const el = document.getElementById("log-console");
    const q = document.getElementById("log-search-input").value.trim().toLowerCase();
    const filtered = allLogs.filter((l) => {
      if (activeLogFilter !== "all" && l.source !== activeLogFilter) return false;
      if (q && !l.text.toLowerCase().includes(q)) return false;
      return true;
    });
    el.innerHTML = filtered
      .map(
        (l) =>
          `<div class="log-line"><span class="log-ts">${l.ts}</span><span class="log-src-${l.source}">${l.text.replace(
            /[&<>]/g,
            (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;" }[c])
          )}</span></div>`
      )
      .join("");
    el.scrollTop = el.scrollHeight;
  }

  document.querySelectorAll("[data-filter]").forEach((btn) => {
    btn.addEventListener("click", () => {
      document.querySelectorAll("[data-filter]").forEach((b) => b.classList.remove("active"));
      btn.classList.add("active");
      activeLogFilter = btn.dataset.filter;
      renderLogs();
    });
  });

  document.getElementById("log-search-input").addEventListener("input", renderLogs);
  document.getElementById("btn-clear-logs").addEventListener("click", () => {
    allLogs = [];
    renderLogs();
  });

  // Root shell & quick actions
  document.querySelectorAll("[data-phone-action]").forEach((btn) => {
    btn.addEventListener("click", async () => {
      const action = btn.dataset.phoneAction;
      toast(t("toast_action_sent", { act: action }));
      const res = await api("/api/phone/action", { method: "POST", body: JSON.stringify({ action }) });
      toast(res.message || "OK");
    });
  });

  document.getElementById("shell-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const inp = document.getElementById("shell-cmd-input");
    const cmd = inp.value.trim();
    if (!cmd) return;
    inp.value = "";
    const outEl = document.getElementById("shell-output");
    if (!outEl.dataset.touched) {
      outEl.textContent = "";
      outEl.dataset.touched = "1";
    }
    outEl.textContent += `$ ${cmd}\n`;
    outEl.scrollTop = outEl.scrollHeight;
    const res = await api("/api/phone/shell", { method: "POST", body: JSON.stringify({ command: cmd }) });
    outEl.textContent += (res.output || "(no output)") + "\n\n";
    outEl.scrollTop = outEl.scrollHeight;
  });

  // eMMC Partition Inspector & Backup
  document.getElementById("btn-probe-emmc").addEventListener("click", async () => {
    toast(t("toast_probing"));
    const res = await api("/api/phone/partitions");
    const tbody = document.getElementById("emmc-table-body");
    if (!res.ok) {
      toast(t("toast_probe_fail", { err: res.error }));
      return;
    }
    tbody.innerHTML = res.partitions
      .map(
        (p) => `<tr class="mdc-data-table__row">
          <td class="mdc-data-table__cell"><strong>${p.name}</strong></td>
          <td class="mdc-data-table__cell mdc-data-table__cell--numeric">${fmtSize(p.size)}</td>
          <td class="mdc-data-table__cell"><span class="badge ${p.status === "OK" ? "badge-ok" : "badge-err"}">${p.status}</span></td>
          <td class="mdc-data-table__cell">
            <button class="mdc-button mdc-button--outlined" onclick="window.backupOne('${p.name}')">
              <span class="mdc-button__label">${t("btn_dump")}</span>
            </button>
          </td>
        </tr>`
      )
      .join("");
    toast(t("toast_probe_ok", { n: res.partitions.length }));
  });

  window.backupOne = async (name) => {
    toast(t("toast_dumping_one", { name }));
    const res = await api("/api/phone/backup", { method: "POST", body: JSON.stringify({ partitions: [name] }) });
    const r = (res.results || [])[0];
    toast(r && r.ok ? t("toast_dump_ok", { name, size: fmtSize(r.bytes) }) : t("toast_dump_fail", { name }));
    refreshAll();
  };

  document.getElementById("btn-backup-efs").addEventListener("click", async () => {
    toast(t("toast_dumping_efs"));
    const res = await api("/api/phone/backup", {
      method: "POST",
      body: JSON.stringify({ partitions: ["modemst1", "modemst2", "fsg", "fsc", "persist"] }),
    });
    const okCount = (res.results || []).filter((r) => r.ok).length;
    toast(t("toast_dump_efs_ok", { n: okCount }));
    refreshAll();
  });

  // SSE live updates
  const evSrc = new EventSource("/api/events");
  evSrc.addEventListener("state", (e) => renderState(JSON.parse(e.data)));
  evSrc.addEventListener("telemetry", (e) => renderTelemetry(JSON.parse(e.data)));
  evSrc.addEventListener("log", (e) => {
    allLogs.push(JSON.parse(e.data));
    if (allLogs.length > 400) allLogs.shift();
    renderLogs();
  });

  applyTranslations();
  api("/api/logs").then((r) => {
    allLogs = r.logs || [];
    renderLogs();
  });
  refreshAll();
  setInterval(refreshAll, 6000);
})();
