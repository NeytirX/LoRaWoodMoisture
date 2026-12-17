// ttn_uplink_formatter.js - TTN v3 custom JavaScript uplink formatter.
//
// Paste into the TTN console: Application > Payload formatters > Uplink >
// Custom Javascript formatter. Do NOT use TTN's built-in "Cayenne LPP"
// formatter: it has no Generic Sensor type (0x64), which channel 4
// (resistance) uses, so it rejects the whole frame and every uplink arrives
// without decoded fields.
//
// fPort 2: the batched payload of the LoRaWAN build (include/uplink_batch.h,
// docs/uplink_profiles.md): several readings per uplink, each with its age.
// fPort 1: Cayenne LPP, one reading (older firmware). Decodes only the LPP
// types the sensor emits, with the same JSON keys as the P2P receiver
// (receiver/src/main.cpp). Channel numbers mirror LPP_CHANNEL_* in
// include/config.h.
//
// Test: node tools/ttn_uplink_formatter.test.js

var CHANNEL_KEYS = {
  1: "wood_mc",
  2: "wood_temp_c",
  3: "indicated_mc",
  4: "resistance_kohm",
  5: "battery_v",
  6: "esp_temp_c",
  7: "temp_fallback",
  8: "adc_nonlinear",
  9: "front_end"
};

function readInt16(b, i) {
  var v = (b[i] << 8) | b[i + 1];
  return v > 0x7fff ? v - 0x10000 : v;
}

// Unsigned field of n bits starting bit `off` (MSB first) after byte `start`.
function readBits(b, start, off, n) {
  var v = 0;
  for (var k = 0; k < n; k++) {
    var bit = off + k;
    v = v * 2 + ((b[start + (bit >> 3)] >> (7 - (bit & 7))) & 1);
  }
  return v;
}

function signed(v, n) {
  return v >= Math.pow(2, n - 1) ? v - Math.pow(2, n) : v;
}

var FRONT_ENDS = ["divider", "oscillator", "none"];

function decodeBatch(input) {
  var b = input.bytes;
  if (b.length < 9) return { data: {}, errors: ["batch payload too short"] };
  var interval = b[1], newestSeq = b[2], lag = b[3];
  var recs = [];
  var i = 4;
  var r, mc, t, flags;
  while (i < b.length) {
    if (readBits(b, i, 0, 1) === 1) {
      if (i + 5 > b.length) return { data: {}, errors: ["truncated full record"] };
      r = readBits(b, i, 1, 16);
      mc = readBits(b, i, 17, 10);
      t = signed(readBits(b, i, 27, 8), 8);
      flags = readBits(b, i, 35, 4);
      i += 5;
    } else {
      if (recs.length === 0) return { data: {}, errors: ["delta record without a full one"] };
      if (i + 3 > b.length) return { data: {}, errors: ["truncated delta record"] };
      r += signed(readBits(b, i, 1, 10), 10);
      mc += signed(readBits(b, i, 11, 7), 7);
      if (t !== -128) t += signed(readBits(b, i, 18, 6), 6);
      i += 3;
    }
    recs.push({ r: r, mc: mc, t: t, flags: flags });
  }
  var n = recs.length;
  var recv = input.recvTime ? new Date(input.recvTime).getTime() : null;
  var readings = [];
  for (var j = 0; j < n; j++) {
    var x = recs[j];
    var age = (lag + (n - 1 - j)) * interval;
    var out = {
      seq: (newestSeq - (n - 1 - j) + 256) % 256,
      minutes_before_uplink: age,
      resistance_kohm: (x.r === 0 || x.r === 0xffff) ? null
        : Math.pow(10, x.r / 6553.4 + 2) / 1000,
      over_range: x.r === 0xffff,
      wood_mc: x.mc === 1023 ? null : x.mc / 10,
      wood_temp_c: x.t === -128 ? null : x.t / 2,
      temp_fallback: x.flags & 1,
      adc_nonlinear: (x.flags >> 1) & 1,
      front_end: FRONT_ENDS[(x.flags >> 2) & 3] || "unknown"
    };
    if (recv !== null) out.time = new Date(recv - age * 60000).toISOString();
    readings.push(out);
  }
  return {
    data: {
      battery_v: b[0] === 255 ? null : 2.5 + b[0] / 100,
      interval_min: interval,
      readings: readings
    }
  };
}

function decodeUplink(input) {
  if (input.fPort === 2) return decodeBatch(input);
  var b = input.bytes;
  var data = {};
  var i = 0;
  while (i + 2 <= b.length) {
    var channel = b[i++];
    var type = b[i++];
    var key = CHANNEL_KEYS[channel] || "ch" + channel;
    var need = { 0x00: 1, 0x02: 2, 0x67: 2, 0x64: 4 }[type];
    if (need === undefined) {
      return { data: data, errors: ["unknown LPP type 0x" + type.toString(16) + " on ch " + channel] };
    }
    if (i + need > b.length) {
      return { data: data, errors: ["truncated LPP entry on ch " + channel] };
    }
    switch (type) {
      case 0x00: data[key] = b[i]; break;                            // digital input
      case 0x02: data[key] = readInt16(b, i) / 100; break;           // analog input, x100
      case 0x67: data[key] = readInt16(b, i) / 10; break;            // temperature, x10
      case 0x64: data[key] = ((b[i] << 24) >>> 0) + (b[i + 1] << 16) // generic sensor,
                           + (b[i + 2] << 8) + b[i + 3]; break;      // uint32, integer kOhm
    }
    i += need;
  }
  return { data: data };
}
