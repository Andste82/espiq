// SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
import { ESPLoader, Transport } from "./esptool.js";

const $ = (selector) => document.querySelector(selector);

const FLASH_BAUD = 460800;
const CONNECTION = {
  "ESP32": "Connect the board by USB.",
  "ESP32-S31": "Connect the board by USB, at the socket for USB-Serial/JTAG and not at the one for High-Speed.",
};
const CONNECTION_DEFAULT = "Connect the board by USB. If it has two ports, both work.";

let firmware = {};
let busy = false;

// ---- Choosing the firmware

const channelName = () => $("input[name=channel]:checked")?.value;
const channel = () => firmware[channelName()];
const image = () => channel()?.chips.find(({ chip }) => chip === $("#chip").value);

function title({ chip, flash_mb, psram }) {
  return `${chip} – needs ${flash_mb} MB flash${psram ? " and PSRAM" : ""}`;
}

function showChips() {
  const before = $("#chip").value;
  $("#chip").replaceChildren(...channel().chips.map((image) => new Option(title(image), image.chip)));
  if (channel().chips.some(({ chip }) => chip === before)) $("#chip").value = before;
  showConnection();
}

function showConnection() {
  $("#connection").textContent = CONNECTION[$("#chip").value] ?? CONNECTION_DEFAULT;
}

async function loadFirmwareList() {
  const response = await fetch("firmware.json", { cache: "no-cache" });
  if (!response.ok) throw new Error(`The list of firmware versions is missing (${response.status}).`);
  firmware = await response.json();
  for (const name of ["release", "nightly"]) {
    $(`input[name=channel][value=${name}]`).disabled = !firmware[name];
    $(`#${name}-name`).textContent = firmware[name]?.name ?? "none yet";
  }
  $(`input[name=channel][value=${firmware.release ? "release" : "nightly"}]`).checked = true;
  showChips();
}

// ---- State of the page

function update() {
  $("#choice").disabled = busy;
  $("#flash").disabled = busy || !image() || !("serial" in navigator);
}

function progress(text, value) {
  $("#progress").hidden = false;
  $("#phase").textContent = text;
  const bar = $("#bar");
  // Without a value, the bar only shows that something is going on.
  if (value === undefined) bar.removeAttribute("value");
  else bar.value = value;
  $("#percent").textContent = value === undefined ? "" : `${Math.floor(value * 100)} %`;
}

function message(text, kind = "") {
  $("#message").textContent = text;
  $("#message").className = `message ${kind}`;
}

function log(text, kind = "") {
  const node = $("#log");
  // Follows new text, unless somebody has scrolled up.
  const atEnd = node.scrollHeight - node.scrollTop - node.clientHeight < 40;
  node.append(Object.assign(document.createElement("span"), { textContent: text, className: kind }));
  if (atEnd) node.scrollTop = node.scrollHeight;
}

/** Runs one action at a time and shows its error. */
async function action(work) {
  if (busy) return;
  busy = true;
  update();
  message("");
  try {
    await work();
  } catch (error) {
    // Closing the list of ports is not an error.
    if (error.name !== "NotFoundError") {
      console.error(error);
      const text = explain(error);
      message(text, "error");
      log(`${text}\n`, "error");
    }
  } finally {
    busy = false;
    update();
  }
}

function explain(error) {
  if (error.name === "InvalidStateError" || /failed to open/i.test(error.message)) {
    return (
      "The serial port cannot be opened. Close other programs that use it, for example SDR software. " +
      "On Linux, your user needs access to it, often through the group dialout."
    );
  }
  return error.message;
}

// ---- Flashing

async function download({ file, sha256 }, name) {
  // The checksum in the address avoids old files from the cache.
  const response = await fetch(`firmware/${name}/${file}?${sha256.slice(0, 16)}`);
  if (!response.ok) throw new Error(`${file} cannot be downloaded (${response.status}).`);
  const data = new Uint8Array(await response.arrayBuffer());
  const hash = new Uint8Array(await crypto.subtle.digest("SHA-256", data));
  const text = [...hash].map((byte) => byte.toString(16).padStart(2, "0")).join("");
  if (text !== sha256) throw new Error(`${file} is damaged, reload the page.`);
  return data;
}

/** Stops before anything is written if the firmware does not fit the chip. */
async function checkChip(loader, target) {
  const found = loader.chip.CHIP_NAME;
  if (found !== target.chip) {
    if (!channel().chips.some(({ chip }) => chip === found)) {
      throw new Error(`This is an ${found}. There is no firmware for it in this version. Nothing was changed.`);
    }
    $("#chip").value = found;
    showConnection();
    throw new Error(
      `This is an ${found}, not an ${target.chip}. Nothing was changed. ` +
        `The chip is now set to ${found}, flash again.`,
    );
  }
  const size = parseInt(await loader.detectFlashSize(), 10);
  if (size < target.flash_mb) {
    throw new Error(
      `This board has only ${size} MB of flash, the firmware needs ${target.flash_mb} MB. Nothing was changed.`,
    );
  }
}

async function flash() {
  const target = image();
  const port = await navigator.serial.requestPort();

  $("#log").replaceChildren();
  log(`ESPIQ ${channel().name} for ${target.chip}\n`, "note");
  progress("Downloading");
  const data = await download(target, channelName());

  progress("Connecting to the chip");
  const transport = new Transport(port);
  const loader = new ESPLoader({
    transport,
    baudrate: FLASH_BAUD,
    terminal: {
      clean() {},
      writeLine: (text) => log(`${text}\n`),
      write: (text) => log(text),
    },
  });
  try {
    try {
      await loader.main();
    } catch (error) {
      throw new Error(
        `${explain(error).replace(/[.\s]*$/, ".")} If the chip does not answer, ` +
          "hold the BOOT button while it connects, and try another USB cable.",
      );
    }
    await checkChip(loader, target);
    progress("Writing", 0);
    await loader.writeFlash({
      fileArray: [{ data, address: 0 }],
      flashSize: "keep",
      flashMode: "keep",
      flashFreq: "keep",
      eraseAll: false,
      compress: true,
      reportProgress: (_, written, total) => progress("Writing", Math.min(1, written / total)),
    });
  } catch (error) {
    progress("Failed", 0);
    throw error;
  } finally {
    // Starts the firmware that is on the chip.
    await loader.after().catch(() => {});
    await transport.disconnect().catch(() => {});
  }
  progress("Flashed and verified", 1);
  log("Flashed and verified\n", "note");
  message("Flashed. If the board does not answer, press its RESET button.", "good");
}

// ---- Events

$("#chip").addEventListener("change", showConnection);
for (const input of document.querySelectorAll("input[name=channel]")) {
  input.addEventListener("change", showChips);
}
$("#flash").addEventListener("click", () => action(flash));
$("#copy").addEventListener("click", async ({ currentTarget: button }) => {
  await navigator.clipboard.writeText($("#log").textContent);
  button.textContent = "Copied";
  setTimeout(() => (button.textContent = "Copy"), 1500);
});
addEventListener("beforeunload", (event) => {
  if (busy) event.preventDefault();
});

$("#unsupported").hidden = "serial" in navigator;
action(loadFirmwareList);
