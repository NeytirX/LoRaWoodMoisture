// tools/ttn_uplink_formatter.test.js - checks the fPort 2 decoder against the
// golden bytes in test/test_uplink_batch/test_main.cpp (test_golden_payload).
// Run: node tools/ttn_uplink_formatter.test.js
var fs = require("fs");
var assert = require("assert");
eval(fs.readFileSync(__dirname + "/ttn_uplink_formatter.js", "utf8"));

var golden = [0xA3, 0x1E, 0x07, 0x00, 0xDD, 0x73, 0x8F, 0x02, 0x88, 0x11, 0x40, 0x41];
var res = decodeUplink({ fPort: 2, bytes: golden, recvTime: "2026-12-17T09:00:00Z" });
assert.ok(!res.errors, JSON.stringify(res.errors));
var d = res.data;
assert.ok(Math.abs(d.battery_v - 4.13) < 1e-9);
assert.strictEqual(d.interval_min, 30);
assert.strictEqual(d.readings.length, 2);
var a = d.readings[0], b = d.readings[1];
assert.strictEqual(a.seq, 6);
assert.strictEqual(b.seq, 7);
assert.strictEqual(a.minutes_before_uplink, 30);
assert.strictEqual(b.minutes_before_uplink, 0);
assert.strictEqual(a.time, "2026-12-17T08:30:00.000Z");
assert.ok(Math.abs(a.resistance_kohm - 2.0e6) / 2.0e6 < 3e-4, a.resistance_kohm);
assert.ok(Math.abs(b.resistance_kohm - 2.1e6) / 2.1e6 < 3e-4, b.resistance_kohm);
assert.strictEqual(a.wood_mc, 12.0);
assert.strictEqual(b.wood_mc, 12.1);
assert.strictEqual(a.wood_temp_c, 10.0);
assert.strictEqual(b.wood_temp_c, 10.5);
assert.strictEqual(b.front_end, "oscillator");
assert.strictEqual(b.adc_nonlinear, 0);
assert.strictEqual(b.temp_fallback, 0);

// fPort 1 still decodes Cayenne LPP: MC 12.34 % on channel 1.
var lpp = decodeUplink({ fPort: 1, bytes: [0x01, 0x02, 0x04, 0xD2] });
assert.strictEqual(lpp.data.wood_mc, 12.34);

// Truncated batch payloads are reported, not decoded.
assert.ok(decodeUplink({ fPort: 2, bytes: golden.slice(0, 11) }).errors);
console.log("formatter: all checks passed");
