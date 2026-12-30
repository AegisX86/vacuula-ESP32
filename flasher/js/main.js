/*
 * Vacuula ESP32 flasher, the page
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of Vacuula (github.com/vacuula/vacuula) by Philip and Jairo, AGPL-3.0
 *
 * The page walks through five steps, each a <section> in index.html:
 *
 *   1 connect    pick the board's port, connect to its bootloader
 *   2 board      what is on it; choose what to do
 *   3 settings   Wi-Fi, names, timezone, certificate (when needed)
 *   4 write      what will be written where; write it
 *   5 done       restart, watch the boot log, say where the board is
 *
 * Everything happens in this browser tab. Nothing is stored (no cookies,
 * no localStorage) and nothing is sent anywhere: the only requests are
 * for this page's own files. The Wi-Fi password and the private key exist
 * in this tab's memory and on the board, and in the backup file only if
 * the user saves one.
 */
import { Board, webSerialAvailable } from "./board.js";
import { backupText, describeCertificate, findCertificateAndKey, keyMatchesCertificate, makeCertificate } from "./certificate.js";
import { buildsFor, loadBuild, loadManifest } from "./firmware.js";
import { hex, parseTable, settingsPartition, updatePlan } from "./partitions.js";
import { DEFAULT_SETTINGS, SETTING_KEYS, blankPartition, buildPartition, findProblems, readPartition } from "./settings.js";
import { POSIX_RULES } from "./timezones.js";

// ---------------------------------------------------------------------------
//   State
// ---------------------------------------------------------------------------

const state = {
  manifest: null, // firmware/manifest.json, or null when there is no package
  board: null, // the connected Board
  partitions: null, // the board's partition table, parsed
  current: null, // what its settings partition holds (readPartition)
  build: null, // the manifest build that fits the board
  files: null, // that build's files, checked: { role: { offset, data } }
  newPartitions: null, // the partition table in that build, parsed
  plan: null, // updatePlan(): can new firmware go over what is there?
  action: null, // "install", "update", "settings", "erase-settings" or "erase-all"
  settings: null, // the settings about to be written
  newCertificate: null, // { certificate, privateKey, hostname } made on this page
  ownFiles: null, // { certificate, privateKey } from the user's files
  writing: false,
  heardFromBoard: false, // a line of the boot log has arrived since the restart
};

// How long the board may stay silent after a restart before the page
// suggests pressing RST
const SILENCE_BEFORE_HINT_MS = 8000;

const $ = (id) => document.getElementById(id);
const form = $("settings-form");

// What each action does, for the choice list and the write step
const ACTIONS = {
  install: {
    title: "Install",
    text: "Erase the board and put the firmware and your settings on it. Robots, maps and runs saved on the board are lost.",
    warning: "Everything on the board is erased, including robots, maps and runs.",
  },
  update: {
    title: "Update the firmware",
    text: "Put this firmware on the board and keep its settings, robots, maps and runs.",
  },
  settings: {
    title: "Change the settings",
    text: "Change the Wi-Fi details, names, timezone or certificate. The firmware, robots and maps stay.",
  },
  "erase-settings": {
    title: "Erase the settings",
    text: "Make the board forget its Wi-Fi details and certificate. Same as holding BOOT for 10 seconds while it runs.",
    warning: "The board forgets its Wi-Fi details and certificate until new settings are written.",
  },
  "erase-all": {
    title: "Erase everything",
    text: "Wipe the whole flash. The board does nothing until firmware is installed again.",
    warning: "Everything on the board is erased: firmware, settings, robots, maps and runs.",
  },
};

// ---------------------------------------------------------------------------
//   Small helpers
// ---------------------------------------------------------------------------

/**
 * Show one step's section and the ones before it; hide those after. The
 * done step stands alone: the board has restarted, so the earlier steps'
 * buttons would only reach a closed port. "Start over" goes back.
 */
function showStep(name) {
  const order = ["connect", "board", "settings", "write", "done"];
  const index = order.indexOf(name);
  for (const [position, step] of order.entries()) {
    $(`step-${step}`).hidden = name === "done" ? step !== "done" : position > index;
  }
  // The settings step is skipped by the actions that don't need it
  if (index > order.indexOf("settings") && !needsSettingsForm()) $("step-settings").hidden = true;
  $(`step-${name}`).scrollIntoView({ behavior: "smooth", block: "start" });
}

/** A status line under a step: kind is "", "good", "warn" or "bad". */
function say(element, text, kind = "") {
  element.textContent = text;
  element.className = "status " + kind;
  element.hidden = !text;
}

const logLines = [];
const LOG_LIMIT = 3000;

/** A line in the log at the bottom of the page. */
function log(line) {
  logLines.push(line);
  if (logLines.length > LOG_LIMIT) logLines.splice(0, logLines.length - LOG_LIMIT);
  $("log-text").textContent = logLines.join("\n");
}

/**
 * Disable every control while the board is busy, so nothing overlaps. The
 * steps sit in one <fieldset>; disabling it disables everything inside
 * without touching each control's own disabled state.
 */
function setBusy(busy) {
  $("page").disabled = busy;
  document.body.classList.toggle("busy", busy);
}

function kilobytes(bytes) {
  return bytes >= 1024 * 1024 ? `${(bytes / 1024 / 1024).toFixed(1)} MB` : `${Math.ceil(bytes / 1024)} KB`;
}

function saveFile(name, text) {
  const link = document.createElement("a");
  link.href = URL.createObjectURL(new Blob([text], { type: "application/x-pem-file" }));
  link.download = name;
  link.click();
  setTimeout(() => URL.revokeObjectURL(link.href), 10000);
}

function saveCertificateBackup(certificate, privateKey) {
  saveFile(`vacuula-certificate-${new Date().toISOString().slice(0, 10)}.pem`, backupText(certificate, privateKey));
}

// ---------------------------------------------------------------------------
//   Step 1: connect
// ---------------------------------------------------------------------------

async function connect() {
  const status = $("connect-status");
  setBusy(true);
  try {
    await state.board?.close();
    state.board = null;
    say(status, "Connecting...");
    state.board = await Board.choose(log);
    await readBoard();
    showStep("board");
  } catch (error) {
    // Closing the port picker without choosing is not an error worth showing
    if (error.name === "NotFoundError") say(status, "");
    else say(status, error.message ?? String(error), "bad");
  } finally {
    setBusy(false);
  }
}

// ---------------------------------------------------------------------------
//   Step 2: the board, and what to do with it
// ---------------------------------------------------------------------------

async function readBoard() {
  const board = state.board;
  say($("connect-status"), "Reading what is on the board...");
  const installed = await board.readInstalled();
  state.partitions = installed.partitions;
  state.current = installed.settingsImage ? readPartition(installed.settingsImage) : null;

  // The firmware package, if this page has one that fits the board
  state.build = state.files = state.newPartitions = state.plan = null;
  if (state.manifest) {
    const builds = buildsFor(state.manifest, board.chipName, board.flashSize);
    if (builds.length) {
      state.build = builds[0];
      state.files = await loadBuild(state.build);
      state.newPartitions = parseTable(state.files.partitions.data);
      state.plan = updatePlan(state.partitions, state.newPartitions);
    }
  }
  say($("connect-status"), `Connected: ${board.description}, ${board.flashSize} flash.`, "good");
  describeBoard();
  offerActions();
}

function describeBoard() {
  const psram = state.board.psramMegabytes;
  const rows = [
    ["Chip", state.board.description],
    ["Flash", state.board.flashSize],
    ["PSRAM", psram === null ? "unknown" : psram === 0 ? "none reported" : `${psram} MB`],
  ];
  const settings = settingsPartition(state.partitions);
  if (!state.partitions) rows.push(["Installed", "nothing (no partition table)"]);
  else if (!settings) rows.push(["Installed", "older layout, before 0.4.0 (no settings area)"]);
  else rows.push(["Installed", "0.4.0 layout or newer"]);

  const current = state.current;
  if (current?.state === "valid") {
    const wifi = current.settings.wifi_ssid ? `Wi-Fi "${current.settings.wifi_ssid}"` : "no Wi-Fi";
    const name = current.settings.hostname ?? DEFAULT_SETTINGS.hostname;
    const certificate = current.settings.tls_certificate ? "certificate" : "no certificate";
    rows.push(["Settings", `${wifi}, ${name}.local, ${certificate}`]);
  } else if (current?.state === "blank") {
    rows.push(["Settings", "none"]);
  } else if (current?.state === "invalid") {
    rows.push(["Settings", `not usable: ${current.problem}`]);
  }

  if (state.build) rows.push(["Package", `${state.manifest.name} ${state.manifest.version}, ${state.build.description}`]);
  else if (state.manifest) rows.push(["Package", `no build for ${state.board.chipName} with ${state.board.flashSize}`]);
  else rows.push(["Package", "none next to this page (settings only)"]);

  const table = $("board-facts");
  table.replaceChildren(
    ...rows.map(([label, value]) => {
      const row = document.createElement("tr");
      const head = document.createElement("th");
      const cell = document.createElement("td");
      head.textContent = label;
      cell.textContent = value;
      row.append(head, cell);
      return row;
    }),
  );

  const hasCertificate = current?.state === "valid" && current.settings.tls_certificate;
  $("backup-current").hidden = !hasCertificate;
  say($("board-warning"), psramProblem(), "warn");
}

/**
 * Why the firmware won't work well on this board, or "" when it has the
 * PSRAM the build needs. Boards with the same chip and flash come with 8,
 * 2 or no PSRAM (N16R8, N16R2, N16) and look alike, so this is easy to get
 * wrong when buying one. It is a warning and doesn't block anything: it
 * goes by what the chip reports, and a wrong report shouldn't lock out a
 * board that would have worked.
 */
function psramProblem() {
  const needed = state.build?.psram_mb;
  const present = state.board.psramMegabytes;
  if (!needed || present === null || present >= needed) return "";
  const reported = present === 0 ? "none" : `${present} MB`;
  return (
    `This firmware needs ${needed} MB of PSRAM and this board reports ${reported}. Without it the server can't take ` +
    `maps from the robots and may not run at all. Look for a board marked N16R8.`
  );
}

/**
 * What has to be confirmed before the chosen action writes, or "" when
 * nothing does.
 */
function writeWarning() {
  const writesFirmware = state.action === "install" || state.action === "update";
  return [ACTIONS[state.action].warning, writesFirmware && psramProblem()].filter(Boolean).join(" ");
}

/** Which actions are possible on this board, and if not, why not. */
function actionAvailability() {
  const hasSettingsArea = Boolean(settingsPartition(state.partitions));
  const noPackage = "There is no firmware for this board next to this page.";
  return {
    install: state.build ? "" : noPackage,
    update: !state.build ? noPackage : state.plan.possible ? "" : state.plan.reason,
    settings: hasSettingsArea ? "" : "The board has no settings area yet. Use Install or Update.",
    "erase-settings": hasSettingsArea ? "" : "The board has no settings area.",
    "erase-all": "",
  };
}

function offerActions() {
  const availability = actionAvailability();
  const list = $("actions");
  list.replaceChildren();
  for (const [name, action] of Object.entries(ACTIONS)) {
    const label = document.createElement("label");
    label.className = "choice";
    const input = document.createElement("input");
    input.type = "radio";
    input.name = "action";
    input.value = name;
    input.disabled = Boolean(availability[name]);
    const title = document.createElement("b");
    title.textContent = action.title;
    const text = document.createElement("span");
    text.textContent = availability[name] || action.text;
    label.append(input, title, text);
    list.append(label);
  }
  // A sensible default: update what is there, or install on an empty board
  const preferred = ["update", "install", "settings"].find((name) => !availability[name]);
  if (preferred) list.querySelector(`input[value="${preferred}"]`).checked = true;
}

function chooseAction() {
  const choice = $("actions").querySelector("input[name=action]:checked");
  if (!choice) return;
  state.action = choice.value;
  if (needsSettingsForm()) {
    // Say why an update asks for settings, which would otherwise be a surprise
    $("settings-why").hidden = state.action !== "update";
    fillForm();
    showStep("settings");
  } else {
    state.settings = null;
    prepareWrite();
  }
}

/**
 * Whether the chosen action needs the settings form. An update needs it
 * when the board has no usable settings: the release firmware has nothing
 * compiled in to fall back on.
 */
function needsSettingsForm() {
  if (state.action === "install" || state.action === "settings") return true;
  if (state.action === "update") return state.plan?.needsSettings || state.current?.state !== "valid";
  return false;
}

// ---------------------------------------------------------------------------
//   Step 3: settings
// ---------------------------------------------------------------------------

/** The browser's own timezone, under the name the table knows it by. */
function browserTimezone() {
  const zone = Intl.DateTimeFormat().resolvedOptions().timeZone;
  return zone in POSIX_RULES ? zone : "Etc/UTC";
}

function fillTimezones(selected, selectedRule) {
  const select = form.elements.timezone;
  const names = Object.keys(POSIX_RULES);
  // A zone the board has that this table doesn't (set by hand, say) stays
  // choosable, with the rule the board has for it
  if (!(selected in POSIX_RULES)) names.unshift(selected);
  select.dataset.otherRule = selectedRule;
  select.replaceChildren(...names.map((name) => new Option(name.replaceAll("_", " "), name, false, name === selected)));
}

/** Put the board's settings (or sensible defaults) into the form. */
function fillForm() {
  const existing = state.current?.state === "valid" ? state.current.settings : {};
  const values = { ...DEFAULT_SETTINGS, timezone: browserTimezone(), ...existing };
  for (const key of SETTING_KEYS) {
    const field = form.elements.namedItem(key);
    if (field && field.tagName === "INPUT") field.value = values[key] ?? "";
  }
  fillTimezones(values.timezone, values.timezone_posix);
  form.elements.static.checked = Boolean(values.static_ip);
  $("static-fields").hidden = !values.static_ip;
  // Open "Advanced" when the board uses any of it, so nothing set is out of sight
  form.querySelector("details.more").open = Boolean(values.static_ip || values.extra_hosts);

  // Keep the current certificate where there is one: robots set up with it
  // keep working. A board updated from before 0.4.0 had its certificate
  // compiled in, from the certs folder, so those files are the way to keep
  // it. Otherwise make a new one.
  const keepable = Boolean(existing.tls_certificate) && state.action !== "install";
  const sources = form.elements.certificate_source;
  form.querySelector("input[name=certificate_source][value=keep]").disabled = !keepable;
  sources.value = keepable ? "keep" : state.action === "update" ? "files" : "new";
  showCertificateChoice();
  showProblems({});
}

/**
 * The settings the form describes, without the certificate. Network
 * names and passwords are taken exactly as typed, since spaces at either
 * end can be part of them; host names and addresses are trimmed.
 */
function readForm() {
  const value = (key) => form.elements[key].value;
  const useStatic = form.elements.static.checked;
  const timezone = value("timezone");
  return {
    wifi_ssid: value("wifi_ssid"),
    wifi_password: value("wifi_password"),
    hostname: value("hostname").trim(),
    static_ip: useStatic ? value("static_ip").trim() : "",
    gateway: useStatic ? value("gateway").trim() : "",
    subnet: useStatic ? value("subnet").trim() : "",
    dns: useStatic ? value("dns").trim() : "",
    extra_hosts: value("extra_hosts").trim(),
    timezone,
    timezone_posix: POSIX_RULES[timezone] ?? form.elements.timezone.dataset.otherRule,
    // Release firmware has no updates over Wi-Fi, so the form doesn't ask
    // for this password; one the board already has is kept as it was
    ota_password: (state.current?.state === "valid" && state.current.settings.ota_password) || "",
  };
}

function showProblems(problems) {
  for (const note of form.querySelectorAll(".problem")) {
    const why = problems[note.dataset.for];
    note.textContent = why ? `This ${why}.` : "";
    note.hidden = !why;
  }
  const first = Object.keys(problems)[0];
  const field = first && form.elements.namedItem(first);
  if (field?.focus) {
    // A problem in "Advanced" opens it, or the message would be out of sight
    const section = field.closest("details");
    if (section) section.open = true;
    field.focus();
  }
}

function showCertificateChoice() {
  const source = form.elements.certificate_source.value;
  $("certificate-files").hidden = source !== "files";
  const notes = {
    keep: "The board keeps the certificate it has. Robots set up with it keep working.",
    new: "A new certificate is made in this browser. Robots set up with an older one have to be set up again.",
    files:
      "Pick cert.pem and privkey.pem from the certs folder of a self-built board, or from data/ssl on a Vacuula " +
      "server, or one backup file saved by this page.",
  };
  $("certificate-note").textContent = notes[source];
}

async function readOwnFiles() {
  const status = $("certificate-files-status");
  state.ownFiles = null;
  const files = [...form.elements.certificate_files.files];
  if (!files.length) return say(status, "");
  if (files.some((file) => file.size > 64 * 1024)) return say(status, "These files are too big to be PEM files.", "bad");

  const found = findCertificateAndKey(await Promise.all(files.map((file) => file.text())));
  if (found.problem) return say(status, found.problem, "bad");
  const matches = await keyMatchesCertificate(found.certificate, found.privateKey);
  if (matches === false) return say(status, "The private key doesn't belong to this certificate.", "bad");
  let facts;
  try {
    facts = await describeCertificate(found.certificate);
  } catch {
    return say(status, "The certificate can't be read.", "bad");
  }
  state.ownFiles = found;
  const checked = matches ? "the key matches" : "the key looks right (this browser can't check this kind)";
  say(status, `Certificate ${facts.fingerprint}..., expires ${facts.expires.toISOString().slice(0, 10)}, ${checked}.`, "good");
}

/** Check the form; if it's all good, go on to the write step. */
async function submitSettings(event) {
  event.preventDefault();
  const settings = readForm();
  const source = form.elements.certificate_source.value;
  const problems = findProblems(settings);
  if (source === "files" && !state.ownFiles) problems.certificate_files = "needs a certificate and its private key";
  showProblems(problems);
  if (Object.keys(problems).length) return;

  setBusy(true);
  try {
    if (source === "keep") {
      settings.tls_certificate = state.current.settings.tls_certificate;
      settings.tls_private_key = state.current.settings.tls_private_key;
    } else if (source === "files") {
      settings.tls_certificate = state.ownFiles.certificate;
      settings.tls_private_key = state.ownFiles.privateKey;
    } else {
      // Made once per page; a new one only if the name it covers changed
      if (state.newCertificate?.hostname !== settings.hostname) {
        state.newCertificate = { ...(await makeCertificate(settings.hostname)), hostname: settings.hostname };
      }
      settings.tls_certificate = state.newCertificate.certificate;
      settings.tls_private_key = state.newCertificate.privateKey;
    }
    buildPartition(settings); // throws if something still doesn't fit
    state.settings = settings;
    prepareWrite();
  } catch (error) {
    say($("settings-status"), error.message ?? String(error), "bad");
  } finally {
    setBusy(false);
  }
}

// ---------------------------------------------------------------------------
//   Step 4: write
// ---------------------------------------------------------------------------

/** What will be written where, as [{ what, offset, data }]. */
function plannedWrites() {
  const settingsArea = settingsPartition(state.action === "install" ? state.newPartitions : state.partitions)
    ?? settingsPartition(state.newPartitions);
  const firmware = () => [
    { what: "Bootloader", ...state.files.bootloader },
    { what: "Partition table", ...state.files.partitions },
    { what: "App slot selector", ...state.files.boot_app0 },
    { what: `Firmware ${state.manifest.version}`, ...state.files.app },
  ];
  const settings = () => [{ what: "Settings", offset: settingsArea.offset, data: buildPartition(state.settings) }];

  switch (state.action) {
    case "install":
      return [...firmware(), ...settings()];
    case "update":
      return state.settings ? [...firmware(), ...settings()] : firmware();
    case "settings":
      return settings();
    case "erase-settings":
      return [{ what: "Settings (erased)", offset: settingsArea.offset, data: blankPartition() }];
    default:
      return [];
  }
}

function prepareWrite() {
  const action = ACTIONS[state.action];
  $("write-title").textContent = action.title;
  const list = $("write-list");
  list.replaceChildren();
  const writes = plannedWrites();
  const lines = state.action === "install" || state.action === "erase-all" ? ["Erase the whole flash"] : [];
  for (const write of writes) lines.push(`${write.what} at ${hex(write.offset)}, ${kilobytes(write.data.length)}`);
  for (const line of lines) {
    const item = document.createElement("li");
    item.textContent = line;
    list.append(item);
  }

  const warning = writeWarning();
  $("write-warning").hidden = !warning;
  $("write-confirm-text").textContent = warning;
  $("write-confirm").checked = false;
  $("write-start").disabled = Boolean(warning);
  say($("write-status"), "");
  $("write-progress").value = 0;
  showStep("write");
}

async function write() {
  const board = state.board;
  const status = $("write-status");
  const progress = $("write-progress");
  let written = false;
  state.writing = true;
  setBusy(true);
  try {
    if (state.action === "erase-all") {
      say(status, "Erasing the whole flash. This takes up to a minute...");
      progress.removeAttribute("value"); // no progress reports while erasing
      await board.eraseEverything();
      progress.value = 1;
    } else {
      say(status, state.action === "install" ? "Erasing, then writing..." : "Writing...");
      await board.write(plannedWrites(), {
        eraseAll: state.action === "install",
        onProgress: (fraction) => (progress.value = fraction),
      });
    }
    say(status, "Written and checked.", "good");
    written = true;
  } catch (error) {
    say(status, `Stopped: ${error.message ?? error}. Connect again and retry; writing twice does no harm.`, "bad");
  } finally {
    state.writing = false;
    setBusy(false);
  }
  if (written) await finish();
}

// ---------------------------------------------------------------------------
//   Step 5: done, and the boot log
// ---------------------------------------------------------------------------

// What the firmware prints on the way up (src/main.cpp), and what to show
const BOOT_MESSAGES = [
  { pattern: /Vacuula ESP32 (\S+)/, text: (match) => `Firmware ${match[1]} started.` },
  { pattern: /settings partition not used: (.*)/, kind: "bad", text: (match) => `The board ignored its settings: ${match[1]}.` },
  { pattern: /no Wi-Fi settings/, kind: "bad", text: () => "The board has no Wi-Fi settings." },
  { pattern: /connecting to Wi-Fi '(.*)'/, text: (match) => `Connecting to "${match[1]}"...` },
  {
    pattern: /Wi-Fi not connected yet/,
    kind: "warn",
    text: () => "Wi-Fi hasn't connected yet. If this stays, check the network name and password (2.4 GHz only).",
  },
  { pattern: /no TLS certificate/, kind: "warn", text: () => "The board has no certificate, so robots can't connect." },
];
const READY = /ready: point your robot at (\S+) port (\d+), web UI at (http:\/\/\S+)/;

async function finish() {
  showStep("done");
  const status = $("done-status");
  $("boot-log").textContent = "";
  $("done-address").hidden = true;
  // A backup is offered for a certificate made here; the user has their own files already
  $("backup-new").hidden = !(state.newCertificate && state.settings?.tls_certificate === state.newCertificate.certificate);
  $("listen-again").hidden = true;

  if (state.action === "erase-all") {
    say(status, "The board is empty. Install firmware on it whenever you like.", "good");
    await state.board.close();
    return;
  }
  say(status, "Restarting the board...");
  // A brand-new board often stays in download mode after its first flash:
  // its port opens, but nothing arrives until RST is pressed
  state.heardFromBoard = false;
  setTimeout(() => {
    if (!state.heardFromBoard && !$("step-done").hidden) {
      say(status, "No word from the board yet. If it didn't restart on its own (brand-new boards often don't after their first flash), press RST on it.", "warn");
    }
  }, SILENCE_BEFORE_HINT_MS);
  let found = false;
  try {
    found = await state.board.restartAndListen(showBootLine);
  } catch (error) {
    log(`restart: ${error.message ?? error}`);
  }
  if (!found) {
    say(status, "Lost the board after the restart. Press RST on it, then pick its port again to see the log.", "warn");
    $("listen-again").hidden = false;
  }
}

function showBootLine(line) {
  state.heardFromBoard = true;
  const bootLog = $("boot-log");
  bootLog.textContent += line + "\n";
  bootLog.scrollTop = bootLog.scrollHeight;

  const status = $("done-status");
  const ready = line.match(READY);
  if (ready) {
    const hostname = state.settings?.hostname ?? state.current?.settings?.hostname;
    say(status, `Ready. Point your robots at ${ready[1]}, port ${ready[2]}.`, "good");
    const link = $("done-link");
    link.href = link.textContent = ready[3];
    $("done-alias").textContent = hostname ? `or http://${hostname}.local/` : "";
    $("done-address").hidden = false;
    return;
  }
  for (const message of BOOT_MESSAGES) {
    const match = line.match(message.pattern);
    if (match) say(status, message.text(match), message.kind ?? "");
  }
}

async function listenAgain() {
  try {
    const port = await navigator.serial.requestPort();
    $("listen-again").hidden = true;
    say($("done-status"), "Listening...");
    await state.board.listenTo(port, showBootLine);
  } catch (error) {
    if (error.name !== "NotFoundError") say($("done-status"), error.message ?? String(error), "bad");
  }
}

// ---------------------------------------------------------------------------
//   Start
// ---------------------------------------------------------------------------

function wireUp() {
  $("connect").addEventListener("click", connect);
  $("choose-action").addEventListener("click", chooseAction);
  $("backup-current").addEventListener("click", () =>
    saveCertificateBackup(state.current.settings.tls_certificate, state.current.settings.tls_private_key),
  );

  form.addEventListener("submit", submitSettings);
  form.elements.static.addEventListener("change", () => ($("static-fields").hidden = !form.elements.static.checked));
  form.elements.show_passwords.addEventListener("change", () => {
    const type = form.elements.show_passwords.checked ? "text" : "password";
    form.elements.wifi_password.type = type;
  });
  for (const radio of form.querySelectorAll("input[name=certificate_source]")) {
    radio.addEventListener("change", showCertificateChoice);
  }
  form.elements.certificate_files.addEventListener("change", readOwnFiles);

  $("write-confirm").addEventListener("change", () => ($("write-start").disabled = !$("write-confirm").checked));
  $("write-start").addEventListener("click", write);
  $("write-back").addEventListener("click", () => showStep(needsSettingsForm() ? "settings" : "board"));
  $("backup-new").addEventListener("click", () =>
    saveCertificateBackup(state.settings.tls_certificate, state.settings.tls_private_key),
  );
  $("listen-again").addEventListener("click", listenAgain);
  $("start-over").addEventListener("click", async () => {
    await state.board?.stopListening();
    await state.board?.close();
    state.board = null;
    say($("connect-status"), "");
    showStep("connect");
  });

  // Leaving mid-write would leave the board half written
  window.addEventListener("beforeunload", (event) => {
    if (state.writing) event.preventDefault();
  });
}

async function start() {
  if (!webSerialAvailable() || !window.isSecureContext) {
    $("unsupported").hidden = false;
    $("step-connect").hidden = true;
    return;
  }
  wireUp();
  try {
    state.manifest = await loadManifest();
    $("version").textContent = `firmware ${state.manifest.version}`;
  } catch (error) {
    $("version").textContent = "no firmware package";
    log(String(error.message ?? error));
  }
  showStep("connect");
}

start();
