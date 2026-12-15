import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

import worker from "../src/index.js";

async function forwarded(batch) {
  const sent = [];
  globalThis.fetch = async (url, init) => {
    sent.push(...JSON.parse(init.body).batch);
    return new Response("{}");
  };
  const request = new Request("https://w.test/e", { method: "POST", body: JSON.stringify({ batch }) });
  const response = await worker.fetch(request, { POSTHOG_KEY: "key" });
  assert.equal(response.status, 200);
  return sent;
}

test("every event Lila sends is forwarded, and others are dropped", async () => {
  const source = ["Telemetry.cpp", "Apprentice.cpp"]
    .map((f) => readFileSync(new URL("../../../src/ui/" + f, import.meta.url), "utf8"))
    .join("");
  const names = new Set([...source.matchAll(/(?:makeEvent|lessonEvent)\("([a-z_]+)"/g)].map((m) => m[1]));
  assert.ok(names.size >= 9);
  const sent = await forwarded([...names, "other"].map((event) => ({ event, distinct_id: "a", properties: {} })));
  assert.deepEqual(new Set(sent.map((e) => e.event)), names);
});

test("the sender's address is never forwarded", async () => {
  const [e] = await forwarded([{ event: "session_start", distinct_id: "a", properties: { $ip: "1.2.3.4" } }]);
  assert.equal(e.properties.$ip, undefined);
  assert.equal(e.properties.$geoip_disable, true);
});
