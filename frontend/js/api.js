/* =====================================================================
   api.js - thin wrapper around the C backend JSON API
   ===================================================================== */
(function () {
  "use strict";

  async function request(path, options) {
    const res = await fetch(path, Object.assign({
      headers: { "Content-Type": "application/json" }
    }, options || {}));

    let payload = null;
    try {
      payload = await res.json();
    } catch (err) {
      payload = null;
    }

    if (!res.ok) {
      const message = (payload && payload.error) || ("HTTP " + res.status);
      throw new Error(message);
    }
    return payload;
  }

  window.TA_API = {
    status(since, generation) {
      const seq = Number.isFinite(since) && since > 0 ? Math.floor(since) : 0;
      let url = "api/status?since=" + seq;
      if (Number.isFinite(generation)) url += "&gen=" + generation;
      return request(url, { method: "GET" });
    },
    start(config) {
      return request("api/start", {
        method: "POST",
        body: JSON.stringify({
          students: config.students,
          chairs: config.chairs,
          speed: config.speed
        })
      });
    },
    stop() {
      return request("api/stop", { method: "POST", body: "{}" });
    },
    reset() {
      return request("api/reset", { method: "POST", body: "{}" });
    },
    setSpeed(speed) {
      return request("api/speed", {
        method: "POST",
        body: JSON.stringify({ speed: speed })
      });
    }
  };
})();
