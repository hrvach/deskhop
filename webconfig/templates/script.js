const mgmtReportId = 6;
var device;
let reportQueue = Promise.resolve();
let saveQueue = Promise.resolve();

const packetType = {
  keyboardReportMsg: 1, mouseReportMsg: 2, outputSelectMsg: 3, firmwareUpgradeMsg: 4, switchLockMsg: 7,
  syncBordersMsg: 8, flashLedMsg: 9, wipeConfigMsg: 10, readConfigMsg: 16, writeConfigMsg: 17, saveConfigMsg: 18,
  rebootMsg: 19, getValMsg: 20, setValMsg: 21, getValAllMsg: 22, proxyPacketMsg: 23
};

function calcChecksum(report) {
  let checksum = 0;
  for (let i = 3; i < 11; i++)
    checksum ^= report[i];

  return checksum;
}

function sendReport(type, payload = [], sendBoth = false) {
  if (!device || !device.opened)
    return Promise.resolve();

  const next = reportQueue.then(async () => {
    if (!device || !device.opened)
      return;

    /* First send this one, if the first one gets e.g. rebooted */
    if (sendBoth) {
      const reportProxy = makeReport(type, payload, true);
      await device.sendReport(mgmtReportId, reportProxy);
    }

    const report = makeReport(type, payload, false);
    await device.sendReport(mgmtReportId, report);
  });

  reportQueue = next.catch(err => {
    console.error('sendReport error:', err);
  });

  return next;
}

function makeReport(type, payload = [], proxy = false) {
  const dataOffset = proxy ? 4 : 3;
  const report = new Uint8Array(12);
  report[0] = 0xaa;
  report[1] = 0x55;
  report[2] = proxy ? packetType.proxyPacketMsg : type;
  if (proxy) {
    report[3] = type;
  }

  if (payload && (Array.isArray(payload) || ArrayBuffer.isView(payload))) {
    const bytes = ArrayBuffer.isView(payload)
      ? new Uint8Array(payload.buffer, payload.byteOffset, payload.byteLength)
      : Uint8Array.from(payload);
    const maxLen = 11 - dataOffset;
    report.set(bytes.subarray(0, maxLen), dataOffset);
  }

  report[11] = calcChecksum(report);
  return report;
}

/* How many of the units the device stores go into one of the units the form shows, so
   a field can be presented in something a person thinks in and still be sent as what the
   firmware expects. Set from form.py; 1 for everything that needs no conversion. */
function scaleOf(element) {
  return Number(element.getAttribute('data-scale')) || 1;
}

const MAX_UINT48 = 0xffffffffffff;
const UINT32_MOD = 0x100000000;

function readUint64Le(view, offset) {
  const byteCount = Math.min(7, view.byteLength - offset);
  let value = 0n;
  for (let i = byteCount - 1; i >= 0; i--) {
    value = (value << 8n) | BigInt(view.getUint8(offset + i));
  }
  return value;
}

function formatFirmwareVersion(value) {
  /* u16 version = major * 1000 + minor + 100; */
  if (value >= 100) {
    const v = value - 100;
    const major = Math.floor(v / 1000);
    const minor = String(v % 1000).padStart(2, '0');
    return `v${major}.${minor}`;
  }
  return `v0.00 (raw ${value})`;
}

function packValue(element, key, dataType) {
  const dataOffset = 1;
  var buffer = new ArrayBuffer(8);
  var view = new DataView(buffer);

  const methods = {
    "uint32": view.setUint32,
    "int32": view.setInt32,
    "uint16": view.setUint16,
    "uint8": view.setUint8,
    "int16": view.setInt16,
    "int8": view.setInt8
  };

  if (dataType === "uint64") {
    if (element.type === 'checkbox') {
      view.setUint8(dataOffset, element.checked ? 1 : 0);
    } else {
      const raw = Number(element.value) * scaleOf(element);
      /* Encode 48-bit little-endian (bytes 1..6; byte 7 stays 0) so both direct
         SET_VAL_MSG (7 value bytes) and proxied PROXY_PACKET_MSG (6 value bytes) match. */
      const clamped = Number.isFinite(raw) ? Math.min(Math.max(0, Math.round(raw)), MAX_UINT48) : 0;
      view.setUint32(dataOffset, clamped % UINT32_MOD, true);
      view.setUint16(dataOffset + 4, Math.floor(clamped / UINT32_MOD), true);
      view.setUint8(dataOffset + 6, 0);
    }
  } else if (dataType in methods) {
    const method = methods[dataType];
    if (element.type === 'checkbox')
      view.setUint8(dataOffset, element.checked ? 1 : 0);
    else
      method.call(view, dataOffset, Number(element.value) * scaleOf(element), true);
  }

  view.setUint8(0, Number(key));
  return new Uint8Array(buffer);
}

window.addEventListener('load', function () {
  if (!("hid" in navigator)) {
    document.getElementById('warning').style.display = 'block';
  }

  this.document.getElementById('menu-buttons').addEventListener('click', function (event) {
    if (event.target.dataset.handler) {
      window[event.target.dataset.handler]();
    }
  });
});

document.getElementById('submitButton').addEventListener('click', async () => { await saveHandler(); });

async function connectHandler() {
  if (device && device.opened)
    return;

  var devices = await navigator.hid.requestDevice({
    filters: [{ vendorId: 0x2e8a, productId: 0x107c, usagePage: 0xff00, usage: 0x10 }]
  });

  if (!devices.length)
    return;

  device = devices[0];
  device.open().then(async () => {
    device.addEventListener('inputreport', handleInputReport);
    document.querySelectorAll('.online').forEach(element => { element.style.opacity = 1.0; });
    await readHandler();
  });
}

async function blinkHandler() {
  await sendReport(packetType.flashLedMsg, []);
}

async function blinkBothHandler() {
  await sendReport(packetType.flashLedMsg, [], true);
}

function getValue(element) {
  if (element.type === 'checkbox')
    return element.checked ? 1 : 0;
  else
    return element.value;
}

function syncNumericBounds(element, value) {
  if (element.type !== 'range' && element.type !== 'number')
    return;

  const num = Number(value);
  if (!Number.isFinite(num))
    return;

  const hasMin = (element.min !== undefined && element.min !== '') ||
    element.getAttribute('data-default-min') !== null;
  if (element.type === 'range' || hasMin) {
    let baseMinStr = element.getAttribute('data-default-min');
    if (baseMinStr === null) {
      baseMinStr = (element.min !== undefined && element.min !== '') ? String(element.min) : '0';
      element.setAttribute('data-default-min', baseMinStr);
    }
    const baseMin = Number(baseMinStr);
    if (Number.isFinite(baseMin)) {
      element.min = String(Math.min(baseMin, num));
    }
  }

  const hasMax = (element.max !== undefined && element.max !== '') ||
    element.getAttribute('data-default-max') !== null;
  if (element.type === 'range' || hasMax) {
    let baseMaxStr = element.getAttribute('data-default-max');
    if (baseMaxStr === null) {
      baseMaxStr = (element.max !== undefined && element.max !== '') ? String(element.max) : '100';
      element.setAttribute('data-default-max', baseMaxStr);
    }
    const baseMax = Number(baseMaxStr);
    if (Number.isFinite(baseMax)) {
      element.max = String(Math.max(baseMax, num));
    }
  }
}

function setValue(element, value) {
  if (element.type === 'checkbox') {
    const checked = Boolean(value);
    element.setAttribute('fetched-value', checked ? 1 : 0);
    element.checked = checked;
  } else {
    syncNumericBounds(element, value);
    element.setAttribute('fetched-value', value);
    element.value = value;
  }
  element.dispatchEvent(new Event('input', { bubbles: true }));
}


function updateElement(key, event) {
  const dataOffset = 4;
  const elements = document.querySelectorAll('[data-key="' + key + '"]');

  if (!elements.length || !event || !event.data)
    return;

  const methods = {
    "uint32": event.data.getUint32,
    "int32": event.data.getInt32,
    "uint16": event.data.getUint16,
    "uint8": event.data.getUint8,
    "int16": event.data.getInt16,
    "int8": event.data.getInt8
  };
  const requiredBytes = {
    "uint8": 1,
    "int8": 1,
    "uint16": 2,
    "int16": 2,
    "uint32": 4,
    "int32": 4,
    "uint64": 6
  };

  /* Update range inputs before companion number inputs so dynamic min/max expansion
     happens before aInput's oninput mirrors the value into aRange. */
  const ordered = Array.from(elements).sort((a, b) =>
    (a.type === 'range' ? 0 : 1) - (b.type === 'range' ? 0 : 1)
  );

  ordered.forEach(element => {
    const dataType = element.getAttribute('data-type');
    if (!(dataType in requiredBytes))
      return;
    if (event.data.byteLength < dataOffset + requiredBytes[dataType])
      return;

    const scale = scaleOf(element);
    let value;
    if (dataType === 'uint64') {
      const raw = readUint64Le(event.data, dataOffset);
      if (Number.isInteger(scale) && scale > 1) {
        const bigScale = BigInt(scale);
        value = Number(raw / bigScale) + Number(raw % bigScale) / scale;
      } else {
        value = Number(raw) / scale;
      }
    } else {
      value = methods[dataType].call(event.data, dataOffset, true) / scale;
    }

    let displayValue = value;
    if (element.hasAttribute('data-hex'))
      displayValue = Math.trunc(value).toString(16);
    else if (element.hasAttribute('data-fw-ver'))
      displayValue = formatFirmwareVersion(value);

    setValue(element, displayValue);
  });
}

async function readHandler() {
  if (!device || !device.opened)
    await connectHandler();

  await sendReport(packetType.getValAllMsg);
}

async function handleInputReport(event) {
  if (!event || !event.data)
    return;
  if (event.reportId !== undefined && event.reportId !== mgmtReportId)
    return;

  const data = new Uint8Array(event.data.buffer, event.data.byteOffset, event.data.byteLength);
  if (data.length < 12)
    return;
  if (data[0] !== 0xaa || data[1] !== 0x55)
    return;
  if (data[2] !== packetType.getValMsg)
    return;
  if (calcChecksum(data) !== data[11])
    return;

  const key = data[3];
  updateElement(key, event);
}

async function rebootHandler() {
  await saveQueue;
  await reportQueue;
  await sendReport(packetType.rebootMsg);
}

async function enterBootloaderHandler() {
  await sendReport(packetType.firmwareUpgradeMsg, [], true);
}

async function valueChangedHandler(element) {
  const key = element.getAttribute('data-key');
  const dataType = element.getAttribute('data-type');

  const origValue = element.getAttribute('fetched-value');
  const newValue = getValue(element);

  if (origValue != newValue) {
    const uintBuffer = packValue(element, key, dataType);

    /* Send to both devices */
    await sendReport(packetType.setValMsg, uintBuffer, true);

    /* Set this as the current value across matching data-key elements */
    document.querySelectorAll('[data-key="' + key + '"]').forEach(el => {
      el.setAttribute('fetched-value', newValue);
    });
  }
}

async function saveHandler() {
  const op = saveQueue.then(async () => {
    await reportQueue;

    if (!device || !device.opened)
      return;

    const elements = document.querySelectorAll('.api');

    for (const element of elements) {
      const origValue = element.getAttribute('fetched-value');

      if (element.hasAttribute('readonly'))
        continue;

      if (origValue != getValue(element))
        await valueChangedHandler(element);
    }
    await sendReport(packetType.saveConfigMsg, [], true);
  });

  saveQueue = op.catch(err => {
    console.error('saveHandler error:', err);
  });

  return op;
}

async function wipeConfigHandler() {
  await sendReport(packetType.wipeConfigMsg, [], true);
}
