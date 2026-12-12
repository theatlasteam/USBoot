/* USBoot Studio — Material 3 Expressive (M3E) Frontend Controller
   Zero-dependency, spring-driven UI | EN/RU | OS-Adaptive RNDIS | Lossless Sparse Resize */
(() => {
  // ---------------------------------------------------------------------------
  // M3E Micro-Interactions: Ripple, Dialogs, Snackbar, Sliding Nav Indicator
  // ---------------------------------------------------------------------------

  function attachRipple(btn) {
    btn.addEventListener("pointerdown", (e) => {
      if (btn.disabled) return;
      const rect = btn.getBoundingClientRect();
      const size = Math.max(rect.width, rect.height);
      const wave = document.createElement("span");
      wave.className = "m3e-ripple";
      wave.style.width = `${size}px`;
      wave.style.height = `${size}px`;
      wave.style.left = `${e.clientX - rect.left - size / 2}px`;
      wave.style.top = `${e.clientY - rect.top - size / 2}px`;
      btn.appendChild(wave);
      wave.addEventListener("animationend", () => wave.remove(), { once: true });
    });
  }

  document.querySelectorAll(".m3e-btn").forEach(attachRipple);

  // Native M3E Dialog wrapper
  function createDialogController(id) {
    const el = document.getElementById(id);
    const open = () => {
      el.classList.add("open");
      el.setAttribute("aria-hidden", "false");
      const firstInput = el.querySelector("input");
      if (firstInput) setTimeout(() => firstInput.focus(), 120);
    };
    const close = () => {
      el.classList.remove("open");
      el.setAttribute("aria-hidden", "true");
    };
    el.querySelectorAll("[data-dialog-close]").forEach((node) => {
      node.addEventListener("click", close);
    });
    return { el, open, close };
  }

  const createDialog = createDialogController("dialog-create-userdata");
  const resizeDialog = createDialogController("dialog-resize-userdata");

  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape") {
      createDialog.close();
      resizeDialog.close();
    }
  });

  // Native M3E Snackbar
  const snackbarEl = document.getElementById("app-snackbar");
  const snackbarLabel = document.getElementById("snackbar-label");
  let snackTimer = null;

  function dismissToast() {
    snackbarEl.classList.remove("open");
    snackbarEl.setAttribute("aria-hidden", "true");
    if (snackTimer) {
      clearTimeout(snackTimer);
      snackTimer = null;
    }
  }

  document.getElementById("snackbar-dismiss").addEventListener("click", dismissToast);

  function toast(msg) {
    snackbarLabel.textContent = msg;
    snackbarEl.classList.add("open");
    snackbarEl.setAttribute("aria-hidden", "false");
    if (snackTimer) clearTimeout(snackTimer);
    snackTimer = setTimeout(dismissToast, 4200);
  }

  // Sliding M3E Navigation Pill Indicator
  const navTrack = document.getElementById("main-tab-bar");
  const navIndicator = document.getElementById("nav-indicator");
  const navTabs = Array.from(navTrack.querySelectorAll(".m3e-nav-tab"));
  const tabKeys = ["dashboard", "logs", "shell", "emmc"];
  let activeTabKey = "dashboard";

  function moveNavIndicator(tabEl, instant = false) {
    if (!tabEl) return;
    if (instant) {
      navIndicator.style.transition = "none";
    }
    const left = tabEl.offsetLeft - 6;
    navIndicator.style.width = `${tabEl.offsetWidth}px`;
    navIndicator.style.transform = `translateX(${left}px)`;
    if (instant) {
      // Force reflow then restore spring transition
      void navIndicator.offsetWidth;
      navIndicator.style.transition = "";
    }
  }

  function activateTab(key) {
    activeTabKey = key;
    let activeBtn = null;
    navTabs.forEach((btn) => {
      const isMatch = btn.dataset.tab === key;
      btn.classList.toggle("active", isMatch);
      btn.setAttribute("aria-selected", isMatch ? "true" : "false");
      btn.tabIndex = isMatch ? 0 : -1;
      if (isMatch) activeBtn = btn;
    });
    tabKeys.forEach((k) => {
      document.getElementById(`panel-${k}`).classList.toggle("active", k === key);
    });
    moveNavIndicator(activeBtn);
  }

  navTabs.forEach((btn) => {
    btn.addEventListener("click", () => activateTab(btn.dataset.tab));
  });

  window.addEventListener("resize", () => {
    const activeBtn = navTabs.find((b) => b.dataset.tab === activeTabKey);
    moveNavIndicator(activeBtn, true);
  });

  // ---------------------------------------------------------------------------
  // Localization (EN / RU)
  // ---------------------------------------------------------------------------
  const dict = window.USBOOT_I18N || { en: {}, ru: {} };
  let lang =
    localStorage.getItem("usboot-lang") ||
    (navigator.language && navigator.language.toLowerCase().startsWith("ru") ? "ru" : "en");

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

    // Reposition sliding nav pill after text width changes
    requestAnimationFrame(() => {
      const activeBtn = navTabs.find((b) => b.dataset.tab === activeTabKey);
      moveNavIndicator(activeBtn, false);
    });
  }

  document.getElementById("btn-lang-toggle").addEventListener("click", () => {
    lang = lang === "en" ? "ru" : "en";
    localStorage.setItem("usboot-lang", lang);
    applyTranslations();
  });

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

  // ---------------------------------------------------------------------------
  // Dark / Light Theme
  // ---------------------------------------------------------------------------
  const themeBtn = document.getElementById("btn-theme-toggle");
  const themeIcon = document.getElementById("theme-icon");

  if (localStorage.getItem("usboot-dark") === "1") {
    document.body.classList.add("dark-theme");
    themeIcon.textContent = "light_mode";
  }

  themeBtn.addEventListener("click", () => {
    const dark = document.body.classList.toggle("dark-theme");
    localStorage.setItem("usboot-dark", dark ? "1" : "0");
    themeIcon.textContent = dark ? "light_mode" : "dark_mode";
  });

  // ---------------------------------------------------------------------------
  // State, OS-Adaptive RNDIS & Telemetry (Wavy Progress)
  // ---------------------------------------------------------------------------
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
    if (!sel || document.activeElement === sel) return;
    const names = imgs.map((i) => i.name);
    if (currentVal && !names.includes(currentVal)) names.unshift(currentVal);
    const sig = names.join("\0") + "\0::" + (currentVal || "");
    if (sel.dataset.sig === sig) return;
    sel.dataset.sig = sig;
    sel.innerHTML = names
      .map((n) => `<option value="${n}" ${n === currentVal ? "selected" : ""}>${n}</option>`)
      .join("");
    if (currentVal) sel.value = currentVal;
  }

  const wavyWrap = document.getElementById("stream-progress");
  const wavyActive = document.getElementById("stream-progress-active");

  function renderTelemetry(stats) {
    const mbps = Number(stats.mbps || 0);
    document.getElementById("stat-read").textContent = `${((stats.read_bytes || 0) / (1024 * 1024)).toFixed(1)} MB`;
    document.getElementById("stat-write").textContent = `${((stats.write_bytes || 0) / (1024 * 1024)).toFixed(1)} MB`;
    document.getElementById("stat-mbps").textContent = `${mbps.toFixed(2)} MB/s`;
    document.getElementById("stat-disk").textContent = stats.active_disk || "idle";
    document.getElementById("stat-ops").textContent = t("metric_ops", { n: (stats.ops || 0).toLocaleString() });

    const pct = Math.min(100, Math.round((mbps / 25) * 100));
    const isFlowing = mbps > 0.05 || Boolean(appState && appState.connected);
    const visualPct = isFlowing ? Math.max(12, pct) : 0;
    wavyActive.style.width = `${visualPct}%`;
    wavyWrap.classList.toggle("is-flowing", isFlowing);
    wavyWrap.setAttribute("aria-valuenow", String(pct));
  }

  function renderState(st) {
    appState = st;
    if (!osUserPicked && st.platform) {
      selectedOS = st.platform;
      document.querySelectorAll("[data-os]").forEach((b) => b.classList.toggle("active", b.dataset.os === selectedOS));
    }

    const pill = document.getElementById("top-status-pill");
    const dot = document.getElementById("top-status-dot");
    const txt = document.getElementById("top-status-text");
    const stateMode = st.connected ? "streaming" : st.running ? "listening" : "idle";
    pill.dataset.state = stateMode;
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
    try {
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
    } catch (err) {
      console.warn("Refresh failed:", err);
    }
  }

  // ---------------------------------------------------------------------------
  // Actions: Stream, Fastboot, Copy, Refresh, Userdata Dialogs
  // ---------------------------------------------------------------------------
  ["system", "vendor", "userdata", "boot_img"].forEach((key) => {
    const sel = document.getElementById(`sel-${key}`);
    if (!sel) return;
    sel.addEventListener("change", async () => {
      const val = sel.value;
      sel.dataset.sig = "";
      try {
        const res = await api("/api/config", { method: "POST", body: JSON.stringify({ [key]: val }) });
        if (res.state) renderState(res.state);
      } catch (err) {
        toast(err.message || "Failed to update image selection");
      }
    });
  });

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

  const refreshBtn = document.getElementById("btn-refresh-all");
  refreshBtn.addEventListener("click", () => {
    refreshBtn.classList.remove("spinning");
    void refreshBtn.offsetWidth;
    refreshBtn.classList.add("spinning");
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

  // ---------------------------------------------------------------------------
  // Live Logs
  // ---------------------------------------------------------------------------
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

  // ---------------------------------------------------------------------------
  // Root Shell & Quick Device Controls
  // ---------------------------------------------------------------------------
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

  // ---------------------------------------------------------------------------
  // eMMC Partition Inspector & Backup
  // ---------------------------------------------------------------------------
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
        (p) => `<tr>
          <td><strong>${p.name}</strong></td>
          <td class="num">${fmtSize(p.size)}</td>
          <td><span class="badge ${p.status === "OK" ? "badge-ok" : "badge-err"}">${p.status}</span></td>
          <td>
            <button type="button" class="m3e-btn m3e-btn--outlined m3e-btn--sm" onclick="window.backupOne('${p.name}')">
              <span>${t("btn_dump")}</span>
            </button>
          </td>
        </tr>`
      )
      .join("");
    tbody.querySelectorAll(".m3e-btn").forEach(attachRipple);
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

  // ---------------------------------------------------------------------------
  // SSE Live Updates & Bootstrap
  // ---------------------------------------------------------------------------
  const evSrc = new EventSource("/api/events");
  evSrc.addEventListener("state", (e) => renderState(JSON.parse(e.data)));
  evSrc.addEventListener("telemetry", (e) => renderTelemetry(JSON.parse(e.data)));
  evSrc.addEventListener("log", (e) => {
    allLogs.push(JSON.parse(e.data));
    if (allLogs.length > 400) allLogs.shift();
    renderLogs();
  });

  applyTranslations();
  // Position sliding pill once fonts are ready
  requestAnimationFrame(() => moveNavIndicator(navTabs[0], true));
  if (document.fonts && document.fonts.ready) {
    document.fonts.ready.then(() => {
      const activeBtn = navTabs.find((b) => b.dataset.tab === activeTabKey);
      moveNavIndicator(activeBtn, true);
    });
  }

  api("/api/logs")
    .then((r) => {
      allLogs = r.logs || [];
      renderLogs();
    })
    .catch(() => {});

  refreshAll();
  setInterval(refreshAll, 6000);
})();
