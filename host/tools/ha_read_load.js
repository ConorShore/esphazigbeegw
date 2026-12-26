// SPDX-License-Identifier: AGPL-3.0-or-later
// Traffic generator for link measurements (docs/measurements/M8-missed-acks.md).
//
// Paste into the browser console of a Home Assistant page that is signed in, then run for example
//     haReadLoad('00:11:22:33:44:55:66:77', 20000, 40).then(console.log)
// It reads the on/off attribute of one ZHA device over and over, one request at a time: each read is
// one frame from the coordinator, the device's response and a second frame from the coordinator.
// With a 40 ms pause this gives about 14 reads per second. haReadLoad.state shows progress;
// set haReadLoad.state.stop = true to end early.
//
// It opens its own WebSocket. The page's own connection is closed by the frontend some minutes after
// the tab is hidden, which silently stops a generator that uses it. Pauses are made of ping round
// trips, not timers, because browsers throttle timers in hidden tabs.
function haReadLoad(ieee, count, pauseMs = 40, endpoint = 1) {
  const st = (haReadLoad.state = { n: 0, err: 0, lastErr: null, stop: false, running: true, started: Date.now() });
  return new Promise((resolve) => {
    const ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/api/websocket');
    let id = 1;
    const pending = new Map();
    const call = (msg) =>
      new Promise((res, rej) => {
        const i = id++;
        pending.set(i, { res, rej });
        ws.send(JSON.stringify(Object.assign({ id: i }, msg)));
      });
    const finish = (why) => {
      st.running = false;
      st.ended = Date.now();
      st.why = why;
      try { ws.close(); } catch (e) { /* already closed */ }
      resolve(st);
    };
    ws.onclose = (e) => {
      for (const p of pending.values()) p.rej(new Error('closed'));
      if (st.running) finish('closed ' + e.code);
    };
    ws.onmessage = (ev) => {
      const m = JSON.parse(ev.data);
      if (m.type === 'auth_required') {
        const token = document.querySelector('home-assistant').hass.auth.data.access_token;
        ws.send(JSON.stringify({ type: 'auth', access_token: token }));
      } else if (m.type === 'auth_invalid') {
        st.lastErr = 'auth_invalid';
        finish('auth');
      } else if (m.type === 'auth_ok') {
        (async () => {
          let done = 0;
          while (done < count && !st.stop) {
            try {
              await call({ type: 'zha/devices/clusters/attributes/value', ieee, endpoint_id: endpoint,
                           cluster_id: 6, cluster_type: 'in', attribute: 0 });
              st.n++;
              done++;
            } catch (e) {
              st.err++;
              st.lastErr = String((e && e.message) || e).slice(0, 200);
              if (ws.readyState !== 1) return;
            }
            const t = performance.now();
            while (performance.now() - t < pauseMs) {
              try { await call({ type: 'ping' }); } catch (e) { return; }
            }
          }
          finish(st.stop ? 'stopped' : 'done');
        })();
      } else {
        const p = pending.get(m.id);
        if (!p) return;
        pending.delete(m.id);
        if (m.type === 'pong') p.res(m);
        else if (m.type === 'result') m.success ? p.res(m.result) : p.rej(new Error(JSON.stringify(m.error)));
      }
    };
  });
}
