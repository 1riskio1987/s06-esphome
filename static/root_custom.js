// S06 IR Blaster v2.2 - Usa direttamente #col_entities, #col_logs e le classi native .tab-header / .tab-container di ESPHome v3
(function () {
  var VER = "2.2";

  function fmtKB(bytes) {
    return (bytes / 1024).toFixed(1) + " KB";
  }

  function fmtUp(sec) {
    if (!sec && sec !== 0) return "--";
    var h = Math.floor(sec / 3600);
    var m = Math.floor((sec % 3600) / 60);
    var s = sec % 60;
    if (h > 0) return h + "h " + m + "m";
    if (m > 0) return m + "m " + s + "s";
    return s + "s";
  }

  function escHtml(s) {
    return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
  }

  function colorLine(line) {
    var m = line.match(/^(\[[^\]]+\])\s*(.*)$/);
    var ts = m ? '<span class="s06-ev-ts">' + escHtml(m[1]) + '</span> ' : "";
    var txt = m ? m[2] : line;
    var cls = "";
    if (/ACCESA|Boot|ON inviato/i.test(txt)) cls = "s06-ev-ok";
    else if (/SPENTA|saltato|OFF inviato|Errore|Timeout/i.test(txt)) cls = "s06-ev-warn";
    else if (/Daikin|Power|cmd/i.test(txt)) cls = "s06-ev-cmd";
    return '<div class="s06-ev-line">' + ts + '<span class="' + cls + '">' + escHtml(txt) + "</span></div>";
  }

  var MEM_BODY =
    '<div class="s06-inner">' +
    '  <div class="s06-bars">' +
    '    <div class="s06-stat">' +
    '      <div class="s06-stat-top"><span>Flash Firmware</span><span id="s06-fl-pct">--%</span></div>' +
    '      <div class="s06-stat-val" id="s06-fl-val">-- <small>KB</small></div>' +
    '      <div class="s06-bar"><i id="s06-fl-bar" style="width:0%;background:linear-gradient(90deg,#1f6feb,#58a6ff)"></i></div>' +
    '    </div>' +
    '    <div class="s06-stat">' +
    '      <div class="s06-stat-top"><span>RAM Statica</span><span id="s06-ram-pct">--%</span></div>' +
    '      <div class="s06-stat-val" id="s06-ram-val">-- <small>KB</small></div>' +
    '      <div class="s06-bar"><i id="s06-ram-bar" style="width:0%;background:linear-gradient(90deg,#8957e5,#bc8cff)"></i></div>' +
    '    </div>' +
    '    <div class="s06-stat">' +
    '      <div class="s06-stat-top"><span>Heap RAM libero</span><span id="s06-hp-lbl">runtime</span></div>' +
    '      <div class="s06-stat-val" id="s06-hp-val">-- <small>KB</small></div>' +
    '      <div class="s06-bar"><i id="s06-hp-bar" style="width:0%;background:linear-gradient(90deg,#238636,#3fb950)"></i></div>' +
    '    </div>' +
    '    <div class="s06-stat">' +
    '      <div class="s06-stat-top"><span>Libreria IR</span><span id="s06-ir-pct">--</span></div>' +
    '      <div class="s06-stat-val" id="s06-ir-val">-- <small>codici</small></div>' +
    '      <div class="s06-bar"><i id="s06-ir-bar" style="width:0%;background:linear-gradient(90deg,#d29922,#e3b341)"></i></div>' +
    '    </div>' +
    '  </div>' +
    '  <div class="s06-meta">' +
    '    <span class="s06-pill"><span class="s06-dot"></span>v' + VER + '</span>' +
    '    <span class="s06-pill" id="s06-reset">Reset: --</span>' +
    '    <span class="s06-pill" id="s06-up">Uptime: --</span>' +
    '    <span class="s06-pill" id="s06-fan">Ventola: --</span>' +
    '  </div>' +
    '</div>';

  var LOG_BODY =
    '<div class="s06-inner">' +
    '  <div class="s06-logbar">' +
    '    <span class="s06-pill">ultimi 40 eventi</span>' +
    '    <button type="button" class="s06-btn" id="s06-ev-btn">↻ Aggiorna</button>' +
    '  </div>' +
    '  <div class="s06-logbox" id="s06-logbox">Caricamento eventi…</div>' +
    '</div>';

  var INNER_STYLE =
    '.s06-inner{padding:10px 12px;box-sizing:border-box}' +
    '.s06-pill{display:inline-flex;align-items:center;gap:5px;padding:2px 8px;border-radius:999px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.15);color:inherit;font-size:11px;font-weight:600}' +
    '.s06-dot{width:6px;height:6px;border-radius:50%;background:#3fb950;box-shadow:0 0 6px #3fb950}' +
    '.s06-bars{display:flex;flex-direction:column;gap:8px}' +
    '.s06-stat{background:rgba(255,255,255,.03);border:1px solid rgba(255,255,255,.10);border-radius:6px;padding:7px 10px}' +
    '.s06-stat-top{display:flex;justify-content:space-between;align-items:baseline;font-size:11.5px;opacity:.72;margin-bottom:2px}' +
    '.s06-stat-val{font-size:14px;font-weight:700;margin-bottom:5px;font-variant-numeric:tabular-nums}' +
    '.s06-stat-val small{font-size:11px;font-weight:500;opacity:.72}' +
    '.s06-bar{height:7px;background:rgba(255,255,255,.1);border-radius:999px;overflow:hidden}' +
    '.s06-bar>i{display:block;height:100%;border-radius:999px;transition:width .4s ease}' +
    '.s06-meta{display:flex;gap:6px;flex-wrap:wrap;margin-top:10px}' +
    '.s06-logbar{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px}' +
    '.s06-btn{background:rgba(255,255,255,.08);border:1px solid rgba(255,255,255,.18);color:inherit;padding:3px 10px;font-size:11px;font-weight:600;cursor:pointer;border-radius:6px}' +
    '.s06-logbox{height:278px;overflow-y:auto;font-family:ui-monospace,"Cascadia Mono",Consolas,monospace;font-size:12px;line-height:1.55;white-space:pre-wrap;word-break:break-word}' +
    '.s06-ev-line{padding:2px 0;border-bottom:1px dashed rgba(255,255,255,.08)}' +
    '.s06-ev-ts{opacity:.55}.s06-ev-ok{color:#3fb950}.s06-ev-warn{color:#d29922}.s06-ev-cmd{color:#58a6ff}';

  var activeRoot = document;

  function q(id) {
    return activeRoot.getElementById ? activeRoot.getElementById(id) : activeRoot.querySelector("#" + id);
  }

  function injectChrome() {
    if (!document.getElementById("s06-nav")) {
      var box = document.createElement("div");
      box.id = "s06-nav";
      var mk = function (href, text, bg) {
        var a = document.createElement("a");
        a.href = href;
        a.textContent = text;
        a.style.background = bg;
        return a;
      };
      box.appendChild(mk("/daikin", "🎛️ Telecomando Daikin", "linear-gradient(135deg,#238636,#2ea043)"));
      box.appendChild(mk("/ir", "📡 Libreria IR", "linear-gradient(135deg,#1f6feb,#388bfd)"));
      document.body.appendChild(box);
    }
    if (!document.getElementById("s06-sig")) {
      var sig = document.createElement("div");
      sig.id = "s06-sig";
      sig.textContent = "Riskio#87 · v" + VER;
      document.body.appendChild(sig);
    }
  }

  function tryInjectIntoEspApp() {
    var app = document.querySelector("esp-app");
    if (!app || !app.shadowRoot) return false;
    var sr = app.shadowRoot;
    if (sr.getElementById("s06-mem-box")) {
      activeRoot = sr;
      return true;
    }

    var colLeft = sr.getElementById("col_entities");
    var colRight = sr.getElementById("col_logs");
    if (!colLeft || !colRight) return false;

    if (!sr.getElementById("s06-sd-style")) {
      var st = document.createElement("style");
      st.id = "s06-sd-style";
      st.textContent = INNER_STYLE;
      sr.appendChild(st);
    }

    var mh = document.createElement("div");
    mh.className = "tab-header";
    mh.textContent = "Memorie S06";
    var mb = document.createElement("div");
    mb.id = "s06-mem-box";
    mb.className = "tab-container";
    mb.innerHTML = MEM_BODY;
    colLeft.appendChild(mh);
    colLeft.appendChild(mb);

    var lh = document.createElement("div");
    lh.className = "tab-header";
    lh.textContent = "Storico eventi S06";
    var lb = document.createElement("div");
    lb.id = "s06-log-box-wrap";
    lb.className = "tab-container";
    lb.innerHTML = LOG_BODY;
    colRight.appendChild(lh);
    colRight.appendChild(lb);

    activeRoot = sr;
    var btn = q("s06-ev-btn");
    if (btn) btn.addEventListener("click", refreshEvents);
    return true;
  }

  async function refreshEvents() {
    var box = q("s06-logbox");
    if (!box) return;
    try {
      var r = await fetch("/ir/events");
      if (!r.ok) return;
      var arr = await r.json();
      if (!arr || !arr.length) {
        box.innerHTML = '<div class="s06-ev-line"><span class="s06-ev-ts">Nessun evento registrato.</span></div>';
        return;
      }
      box.innerHTML = arr.slice().reverse().map(colorLine).join("");
    } catch (e) {}
  }

  async function refresh() {
    try {
      var r = await fetch("/ir/status");
      if (!r.ok) return;
      var j = await r.json();
      var flUsed = j.flash_used || 736000;
      var flTot = j.flash_total || 1083136;
      var ramUsed = j.ram_static || 48600;
      var ramTot = j.ram_total || 262144;
      var heapFree = j.heap_free || 0;
      var cCount = j.codes_count || 0;
      var cMax = j.max_codes || 40;

      var flPct = Math.min(100, Math.round((flUsed * 100) / flTot));
      var ramPct = Math.min(100, Math.round((ramUsed * 100) / ramTot));
      var hpPct = Math.min(100, Math.round((heapFree * 100) / Math.max(1, ramTot - ramUsed)));
      var irPct = Math.min(100, Math.round((cCount * 100) / Math.max(1, cMax)));

      if (!q("s06-fl-pct")) return;
      q("s06-fl-pct").textContent = flPct + "%";
      q("s06-fl-val").innerHTML = fmtKB(flUsed) + " <small>/ " + fmtKB(flTot) + "</small>";
      q("s06-fl-bar").style.width = flPct + "%";

      q("s06-ram-pct").textContent = ramPct + "%";
      q("s06-ram-val").innerHTML = fmtKB(ramUsed) + " <small>/ " + fmtKB(ramTot) + "</small>";
      q("s06-ram-bar").style.width = ramPct + "%";

      q("s06-hp-val").innerHTML = fmtKB(heapFree) + " <small>liberi</small>";
      q("s06-hp-bar").style.width = hpPct + "%";

      q("s06-ir-pct").textContent = irPct + "%";
      q("s06-ir-val").innerHTML = cCount + " <small>/ " + cMax + " codici</small>";
      q("s06-ir-bar").style.width = irPct + "%";

      q("s06-reset").textContent = "Reset: " + (j.reset_reason || "--");
      q("s06-up").textContent = "Uptime: " + fmtUp(j.uptime_s);
      q("s06-fan").textContent = j.fan_running ? ("Ventola: ON " + (j.fan_hz || 0) + " Hz") : "Ventola: OFF";
    } catch (e) {}
  }

  function boot() {
    injectChrome();
    tryInjectIntoEspApp();
    refresh();
    refreshEvents();
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", function () { setTimeout(boot, 600); });
  } else {
    setTimeout(boot, 600);
  }
  setInterval(function () { injectChrome(); tryInjectIntoEspApp(); }, 3000);
  setInterval(function () { refresh(); refreshEvents(); }, 5000);
})();
