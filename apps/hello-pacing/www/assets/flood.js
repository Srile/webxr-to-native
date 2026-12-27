// Posts `count` numbered messages, `burst` at a time, `rate` a second, each stamped with when it was sent.
const pad = 'x'.repeat(256)
onmessage = (e) => {
  const { count, rate, burst } = e.data; let seq = 0; const t0 = Date.now()
  const id = setInterval(() => {
    const due = Math.min(count, Math.floor((Date.now() - t0) * rate / 1000 / burst) * burst)
    while (seq < due) postMessage({ seq: seq++, at: Date.now(), pad })
    if (seq >= count) { clearInterval(id); postMessage({ done: seq, at: Date.now() }) }
  }, 2)
}
