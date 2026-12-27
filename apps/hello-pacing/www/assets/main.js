// A loaded task queue inside an XR session (host.json js.taskBudgetMs, here 4 ms a frame): a worker posts messages
// whose handlers cost `ms` each, first as a steady stream that is more than the budget carries, then in bursts,
// and the page fetches its packed assets all the while. An interval, a chain of timeouts and the session's frames
// are timed through it. Each phase logs what it saw; READY when every message arrived once and in order, every
// fetch answered, the timers kept firing (none held up for more than 150 ms) and no message waited more than a
// second, else FAILED. The same holds with no budget (`adb shell setprop debug.webxr.taskbudget 0`): a pass then
// takes a burst whole.
const q = new URLSearchParams(location.search)
const MS = Number(q.get('ms') ?? 3), SECONDS = Number(q.get('seconds') ?? 6)
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
const session = await navigator.xr.requestSession('immersive-vr')
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
const space = await session.requestReferenceSpace('local')

// What is timed: s is null between phases.
let s = null
const fresh = () => ({ t0: performance.now(), frames: 0, lastFrame: 0, frameGap: 0, late: 0, ticks: 0, lastTick: 0, tickGap: 0, timeouts: 0, timeoutLate: 0, got: 0, order: true, latency: 0, fetched: 0, fetchBad: 0 })
session.requestAnimationFrame(function tick(t, frame) {
  session.requestAnimationFrame(tick)
  const now = performance.now()
  if (s) { if (s.lastFrame) { const gap = now - s.lastFrame; if (gap > s.frameGap) s.frameGap = gap; if (gap > 1.5 * period) s.late++ } s.lastFrame = now; s.frames++ }
  const layer = session.renderState.baseLayer; if (!frame.getViewerPose(space)) return
  gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); gl.clearColor(0.1, 0.2 + 0.2 * Math.sin(t / 300), 0.4, 1); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
})
setInterval(() => { const now = performance.now(); if (s) { if (s.lastTick) s.tickGap = Math.max(s.tickGap, now - s.lastTick); s.lastTick = now; s.ticks++ } }, 10)
let due = performance.now() + 20
setTimeout(function again() { const now = performance.now(); if (s) { s.timeouts++; s.timeoutLate = Math.max(s.timeoutLate, now - due) } due = now + 20; setTimeout(again, 20) }, 20)
const wait = (ms) => new Promise((r) => setTimeout(r, ms))
const spin = (ms) => { const t = performance.now(); while (performance.now() - t < ms) {} }

await wait(2000)  // the session's first frames, the code cache, the runtime settling
const period = 1000 / (session.frameRate ?? 90)
const first = await (await fetch('/assets/main.js')).arrayBuffer()
const failures = []
async function phase(name, rate, burst, fetches) {
  const count = Math.round(rate * SECONDS / burst) * burst
  const worker = new Worker('/assets/flood.js')
  s = fresh(); const st = s
  const done = new Promise((resolve) => {
    worker.onmessage = (e) => {
      const d = e.data
      if (d.done !== undefined) { resolve({ sent: d.done, drained: Date.now() - d.at }); return }
      if (d.seq !== st.got) st.order = false
      st.got++; st.latency = Math.max(st.latency, Date.now() - d.at)
      spin(MS)
    }
  })
  worker.postMessage({ count, rate, burst })
  const loads = Array.from({ length: fetches }, () => fetch('/assets/main.js').then((r) => r.arrayBuffer()).then((b) => { if (b.byteLength === first.byteLength) st.fetched++; else st.fetchBad++ }, () => { st.fetchBad++ }))
  const { sent, drained } = await done; await Promise.all(loads)
  const secs = (performance.now() - st.t0) / 1000
  s = null; worker.terminate()
  console.log(`pacing ${name}: ${st.got}/${sent} messages of ${MS} ms${st.order ? ' in order' : ' OUT OF ORDER'}, held up ${st.latency} ms at most, the last ${drained} ms; ` +
    `interval ${st.ticks} ticks, longest gap ${st.tickGap.toFixed(1)} ms; timeout ${st.timeouts} fired, ${st.timeoutLate.toFixed(1)} ms late at most; fetches ${st.fetched}/${fetches}; ` +
    `${(st.frames / secs).toFixed(1)} fps over ${secs.toFixed(1)} s, ${st.late} late frames, longest ${st.frameGap.toFixed(1)} ms`)
  if (st.got !== sent || sent !== count || !st.order) failures.push(`${name}: ${st.got} of ${count} messages${st.order ? '' : ', out of order'}`)
  if (st.fetched !== fetches) failures.push(`${name}: ${st.fetched} of ${fetches} fetches`)
  if (st.tickGap > 150 || st.ticks < secs * 25) failures.push(`${name}: the 10 ms interval fired ${st.ticks} times in ${secs.toFixed(1)} s, ${st.tickGap.toFixed(0)} ms apart at most`)
  if (st.timeoutLate > 150 || st.timeouts < secs * 12) failures.push(`${name}: the 20 ms timeouts fired ${st.timeouts} times in ${secs.toFixed(1)} s, ${st.timeoutLate.toFixed(0)} ms late at most`)
  if (st.latency > 1000) failures.push(`${name}: a message waited ${st.latency} ms`)
  await wait(500)
}
await phase('quiet', 20, 1, 0)        // 6 % of the thread: what the session does unloaded
await phase('stream', 200, 1, 200)    // 60 % of the thread, every frame over the budget
await phase('bursts', 60, 30, 100)    // 30 messages at once, twice a second: 90 ms of handlers in one go
console.log(failures.length ? `FAILED ${failures.join('; ')}` : 'READY')
