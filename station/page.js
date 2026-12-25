const $ = id => document.getElementById(id);

const regions = {
  world: {
    low: 87.5, high: 108, step: 0.1, code: "Like C201",
    types: ["None", "News", "Current affairs", "Information", "Sport", "Education", "Drama", "Culture", "Science", "Varied",
      "Pop", "Rock", "Easy listening", "Light classical", "Serious classical", "Other music", "Weather", "Finance", "Children",
      "Social affairs", "Religion", "Phone in", "Travel", "Leisure", "Jazz", "Country", "National music", "Oldies", "Folk", "Documentary"]
  },
  america: {
    low: 87.9, high: 107.9, step: 0.2, code: "Call sign",
    types: ["None", "News", "Information", "Sports", "Talk", "Rock", "Classic rock", "Adult hits", "Soft rock", "Top 40", "Country",
      "Oldies", "Soft", "Nostalgia", "Jazz", "Classical", "Rhythm and blues", "Soft R&B", "Foreign language", "Religious music",
      "Religious talk", "Personality", "Public", "College", "Spanish talk", "Spanish music", "Hip-hop", , , "Weather"]
  }
};
const sameType = [[0, 0], [1, 1], [3, 2], [4, 3], [10, 9], [11, 5], [12, 12], [14, 15], [16, 29], [20, 20], [24, 14], [25, 10], [27, 11]];
const presets = {
  natural: { bass: 0, treble: 0, width: 100, compression: "off", limiter: true },
  balanced: { bass: 0, treble: 0, width: 100, compression: "medium", limiter: true },
  loud: { bass: 2, treble: 2, width: 110, compression: "strong", limiter: true },
  speech: { bass: -6, treble: 3, width: 100, compression: "medium", limiter: true }
};
const fields = [
  "region", "freq", "stereo", "stream", "backup", "nowplaying", "silence", "deviation", "pilot", "rds_level", "preemphasis",
  "volume", "bass", "treble", "width", "balance", "compression", "limiter",
  "name", "scroll", "pty", "type_name", "clock", "code", "country", "frequencies", "speech", "traffic",
  "show", "text", "format", "artist", "title"
];
const instant = ["mute", "tone", "announcement"];
const interrupts = ["freq", "stereo"];
const refills = ["stream", "bass", "treble", "width", "balance", "compression", "limiter", "preemphasis", "region"];
const numeric = ["pty", "silence"];
let region = null, saved = null, busy = false, error = "", page = "";

const read = id => {
  const e = $(id);
  return e.type === "checkbox" ? e.checked : e.type === "range" || numeric.includes(id) ? Number(e.value) : e.value;
};
const write = (id, v) => {
  const e = $(id);
  if (id === "region") useRegion(v);
  if (id === "pty" && ![...e.options].some(o => Number(o.value) === v)) e.add(new Option("Type " + v, v));
  if (e.type === "checkbox") e.checked = v; else e.value = v;
};
const changes = () => Object.fromEntries(fields.filter(id => read(id) !== saved[id]).map(id => [id, read(id)]));

function useRegion(name) {
  if (name === region) return;
  const r = regions[name], from = name === "america" ? 0 : 1;
  const type = region ? (sameType.find(pair => pair[from] === read("pty")) || [0, 0])[1 - from] : 0;
  const mhz = Math.min(r.high, Math.max(r.low, r.low + r.step * Math.round((read("freq") - r.low) / r.step)));
  region = name;
  Object.assign($("freq"), { min: r.low, max: r.high, step: r.step });
  $("freq").value = mhz.toFixed(1);
  $("freq-low").textContent = r.low;
  $("freq-high").textContent = r.high;
  for (const b of document.querySelectorAll("[data-step]"))
    b.setAttribute("aria-label", `${b.dataset.step > 0 ? "Up" : "Down"} ${r.step} MHz`);
  $("pty").replaceChildren();
  r.types.forEach((label, number) => $("pty").add(new Option(label, number)));
  $("pty").value = type;
  $("code").placeholder = r.code;
  if (!/^[1-9A-F][0-9A-F]{3}$/i.test($("code").value)) $("code").value = "";
}

const decibels = v => v === 0 ? "Normal" : `${v > 0 ? "+" : "\u2212"}${Math.abs(v)} dB`;
const labels = {
  volume: v => v === 0 ? "Full" : decibels(v),
  bass: decibels,
  treble: decibels,
  width: v => v === 0 ? "Mono" : v === 100 ? "Normal" : v + "%",
  balance: v => v === 0 ? "Centre" : `${Math.abs(v)}% ${v < 0 ? "left" : "right"}`,
  deviation: v => v + " kHz",
  pilot: v => v.toFixed(1) + "%",
  rds_level: v => v.toFixed(1) + " kHz"
};

function draw() {
  const mhz = read("freq").toFixed(1);
  $("freq-out").replaceChildren(mhz, Object.assign(document.createElement("small"), { textContent: "MHz" }));
  $("freq").setAttribute("aria-valuetext", mhz + " MHz");
  for (const id in labels) {
    $(id + "-out").value = labels[id](read(id));
    $(id).setAttribute("aria-valuetext", $(id + "-out").value);
  }
  for (const e of document.querySelectorAll("input[type=range]"))
    e.style.setProperty("--at", 100 * (e.value - e.min) / (e.max - e.min) + "%");
  $("preset").value = Object.keys(presets).find(p => Object.entries(presets[p]).every(([id, v]) => read(id) === v)) || "";
  const changed = Object.keys(changes());
  $("changes").hidden = !changed.length && !error;
  $("undo").hidden = $("apply").hidden = !changed.length;
  $("undo").disabled = $("apply").disabled = busy;
  $("message").textContent = error || (!saved.on_air ? "" :
    changed.some(id => interrupts.includes(id)) ? "The station will go off air for a few seconds." :
    changed.some(id => refills.includes(id)) ? "You'll hear this after a few seconds." : "");
}

function duration(seconds) {
  const m = Math.floor(seconds / 60), h = Math.floor(m / 60), d = Math.floor(h / 24);
  return d ? `${d} d ${h % 24} h` : h ? `${h} h ${m % 60} min` : m ? `${m} min` : "under a minute";
}

const size = bytes => (bytes / 2 ** 30).toFixed(bytes >= 10 * 2 ** 30 ? 0 : 1);
const amount = ([used, total]) => `${size(used)} of ${size(total)} GB`;

function chart(id, values, low, high) {
  const known = values.map((v, i) => [59 - (values.length - 1 - i), v]).filter(p => p[1] !== null);
  if (known.length < 2) return;
  const line = known.map(([x, v]) => `${x} ${(43 - 42 * Math.min(1, Math.max(0, (v - low) / (high - low)))).toFixed(1)}`).join("L");
  $(id).innerHTML = `<path class="area" d="M${known[0][0]} 44L${line}L59 44Z"/><path d="M${line}"/>`;
}

function showSystem(s) {
  const temp = s.temp[s.temp.length - 1];
  $("cpu").textContent = $("side-cpu").textContent = s.cpu.length ? s.cpu[s.cpu.length - 1] + "%" : "Measuring";
  $("temp").textContent = $("side-temp").textContent = temp == null ? "Unknown" : Math.round(temp) + "\u00b0C";
  $("memory").textContent = amount(s.memory);
  $("side-memory").textContent = Math.round(100 * s.memory[0] / s.memory[1]) + "%";
  $("disk").textContent = amount(s.disk);
  $("host").textContent = s.host;
  $("uptime").textContent = duration(s.uptime);
  chart("cpu-chart", s.cpu, 0, 100);
  chart("temp-chart", s.temp, 30, 90);
  $("cores").innerHTML = s.cores.map(v => `<div class="bar"><i style="width:${Number(v)}%"></i></div>`).join("");
}

function show(s) {
  const edited = saved ? changes() : {};
  saved = s.settings;
  for (const id of fields) if (!(id in edited)) write(id, saved[id]);
  if (!busy) for (const id of instant) write(id, saved[id]);
  $("heading").textContent = document.title = saved.name || "Station";
  $("state").textContent = {
    "on air": s.seconds < 60 ? "On air" : "On air for " + duration(s.seconds), off: "Off air", starting: "Going on air", retrying: "Off air"
  }[s.state];
  $("power").textContent = saved.on_air ? "Go off air" : "Go on air";
  $("power").classList.toggle("primary", !saved.on_air);
  $("power").disabled = busy;
  $("alarms").hidden = !s.alarms.length;
  if ($("alarms").dataset.now !== s.alarms.join()) {
    $("alarms").dataset.now = s.alarms.join();
    $("alarms").replaceChildren(...s.alarms.map(a => Object.assign(document.createElement("li"), { textContent: a })));
  }
  const song = s.song || {};
  $("song-title").textContent = song.title || (saved.stream ? "No song info" : "No stream yet");
  $("song-artist").textContent = song.artist || (saved.stream ? "" : "Add your stream under Transmitter to get started.");
  $("art").hidden = !song.art;
  if (song.art && $("art").getAttribute("src") !== song.art) $("art").src = song.art;
  $("showing").textContent = $("showing-now").textContent = s.showing || "Nothing yet";
  $("source").textContent = s.state !== "on air" ? "Nothing, off air" : saved.tone !== "off" ? "Test tone" : s.source === "backup" ? "Backup stream" : "Main stream";
  $("on-freq").textContent = saved.freq.toFixed(1) + " MHz";
  $("on-mode").textContent = (saved.stereo ? "Stereo" : "Mono") + (saved.mute ? ", muted" : "");
  $("on-name").textContent = saved.name;
  $("on-timing").textContent = s.dma ? "Hardware" : "CPU, using a whole core";
  $("password-note").textContent = s.password ? "A password is set. Leave the box empty to remove it." : "Anyone on your network can use this page.";
  $("password-save").textContent = s.password ? "Change" : "Set";
  showSystem(s.system);
  draw();
}

async function ask(path, body) {
  const r = await fetch(path, body && { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
  const answer = await r.json();
  if (!r.ok) throw new Error(answer.error);
  return answer;
}

async function send(body) {
  busy = true;
  $("power").disabled = true;
  draw();
  try {
    const answer = await ask("/settings", body);
    for (const id in body) if (fields.includes(id)) write(id, saved[id] = answer.settings[id]);
    error = "";
    busy = false;
    show(answer);
  } catch (e) {
    busy = false;
    error = "Couldn't apply that: " + e.message;
    for (const id of instant) write(id, saved[id]);
    $("power").disabled = false;
    draw();
  }
}

function showLevel(id, share, label, over) {
  $(id).style.width = 100 * Math.min(1, Math.max(0, share)) + "%";
  $(id).classList.toggle("over", over);
  $(id + "-out").textContent = label;
}

async function refreshLevels() {
  if (page !== "overview" || document.hidden || !saved) return;
  const m = await ask("/meters").catch(() => ({}));
  for (const side of ["left", "right"])
    showLevel(side, (m[side] + 48) / 48 || 0, m[side] == null ? "Off" : m[side] <= -60 ? "Silent" : m[side].toFixed(0) + " dB", m[side] >= 0);
  showLevel("modulation", m.deviation / 75 || 0, m.deviation == null ? "Off" : m.deviation.toFixed(0) + " kHz", m.deviation > 75.5);
}

function showEvents(id, events) {
  const today = new Date().toDateString();
  $(id).replaceChildren(...(events.length ? events : [{ text: "Nothing yet" }]).map(e => {
    const item = document.createElement("li"), when = document.createElement("time"), at = new Date(e.time * 1000);
    if (e.time) when.textContent = at.toLocaleString([], at.toDateString() === today ? { timeStyle: "short" } : { month: "short", day: "numeric", hour: "2-digit", minute: "2-digit" });
    item.append(...(e.time ? [when] : []), e.text);
    return item;
  }));
}

async function refresh() {
  if (busy) return;
  try {
    const s = await ask("/status");
    if (!busy) show(s);
    if (page === "overview" || page === "system") {
      const events = await ask("/events");
      showEvents("recent", events.slice(0, 4));
      showEvents("log", events);
    }
  } catch {
    $("state").textContent = "Can't reach the Pi";
    $("power").disabled = true;
  }
}

function open() {
  const links = [...document.querySelectorAll("nav a")];
  const link = links.find(a => a.hash === location.hash) || links[0];
  page = link.hash.slice(1);
  for (const a of links) {
    if (a === link) a.setAttribute("aria-current", "page"); else a.removeAttribute("aria-current");
    $("page-" + a.hash.slice(1)).hidden = a !== link;
  }
  scrollTo(0, 0);
  refresh();
}

function edited() {
  if (!saved) return;
  error = "";
  draw();
}

$("region").addEventListener("input", () => useRegion($("region").value));
$("preset").addEventListener("input", () => { Object.entries(presets[$("preset").value] || {}).forEach(([id, v]) => write(id, v)); edited(); });
for (const id of fields) $(id).addEventListener("input", edited);
for (const id of instant) $(id).addEventListener("input", () => send({ [id]: read(id) }));
for (const b of document.querySelectorAll("[data-step]"))
  b.addEventListener("click", () => { $("freq").value = (read("freq") + b.dataset.step * regions[region].step).toFixed(1); edited(); });
$("apply").addEventListener("click", () => send(changes()));
$("undo").addEventListener("click", () => { fields.forEach(id => write(id, saved[id])); edited(); });
$("power").addEventListener("click", () => send({ on_air: !saved.on_air }));
$("password-save").addEventListener("click", async () => {
  try {
    await ask("/password", { password: $("password").value });
    location.reload();
  } catch (e) {
    $("password-note").textContent = "Couldn't do that: " + e.message;
  }
});
$("theme").value = chosen();
$("theme").addEventListener("change", () => { try { localStorage.setItem("theme", $("theme").value); } catch {} paint(); });
addEventListener("hashchange", open);
open();
setInterval(refresh, 3000);
setInterval(refreshLevels, 200);
