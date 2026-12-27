// fetch against a real HTTP server (apps/hello-fetch/server.py on the development machine, reached through
// `adb reverse tcp:8724 tcp:8724`): the responses a server may give must arrive whole (gzip with a Content-Length,
// identity, chunked, close-delimited, 204/304, HEAD, a redirect, an error status), the ones cut short of what they
// announced must reject, a Request's stream body must reach the server through fetch(request, init), and an
// AbortSignal must reject the fetch in flight. The log says which pass, then PASS n/n and READY (or FAILED: names).
const B = 'http://127.0.0.1:8724'
const results = [], failed = []
const log = (s) => console.log(s)
const check = (name, ok, detail = '') => { results.push(!!ok); if (!ok) failed.push(name); log(`${ok ? 'ok ' : 'BAD'} ${name}${detail ? ': ' + detail : ''}`) }
const bodySum = (u8) => { let s = 0; for (let i = 0; i < u8.length; i++) s = (s + u8[i] * (i % 251 + 1)) >>> 0; return s }  // as body_sum in server.py
const wait = (ms) => new Promise((r) => setTimeout(r, ms))
let unhandled = 0; addEventListener('unhandledrejection', (e) => { unhandled++; log('unhandledrejection: ' + (e.reason?.message ?? e.reason)) })

// A response that must arrive, with the body the server says it sent (X-Body-Length / X-Body-Sum: the decoded body).
async function whole(name, path, init, also = () => true) {
  try {
    const res = await fetch(B + path, init)
    const u8 = new Uint8Array(await res.arrayBuffer())
    const len = +res.headers.get('x-body-length'), sum = +res.headers.get('x-body-sum')
    const ok = res.status === 200 && u8.length === len && bodySum(u8) === sum && also(res, u8)
    check(name, ok, `${res.status}, ${u8.length} of ${len} bytes, sum ${bodySum(u8) === sum ? 'same' : 'DIFFERS'}, content-length=${res.headers.get('content-length')} content-encoding=${res.headers.get('content-encoding')} transfer-encoding=${res.headers.get('transfer-encoding')}`)
  } catch (e) { check(name, false, `${e?.name}: ${e?.message}`) }
}
// A response cut short: the fetch (or reading its body) must reject with a TypeError that carries no exception text.
async function cut(name, path) {
  try {
    const res = await fetch(B + path); const u8 = new Uint8Array(await res.arrayBuffer())
    check(name, false, `resolved: ${res.status} with ${u8.length} of ${res.headers.get('x-body-length')} bytes`)
  } catch (e) { check(name, e instanceof TypeError && !/java\.|Exception|0x[0-9a-f]{4}/i.test(e.message), `${e?.name}: ${e?.message}`) }
}
const streamOf = (...parts) => new ReadableStream({ start: (c) => { for (const p of parts) c.enqueue(new TextEncoder().encode(p)); c.close() } })

async function run() {
  let stats0
  try { stats0 = await (await fetch(B + '/stats')).json() } catch (e) { check(`the test server at ${B} (python3 apps/hello-fetch/server.py; adb reverse tcp:8724 tcp:8724)`, false, `${e?.name}: ${e?.message}`); return }

  await whole('identity with Content-Length', '/identity')
  await whole('identity, 352 kB', '/big')
  await whole('empty body, Content-Length: 0', '/empty')
  await whole('gzip with Content-Length', '/gzip')
  await whole('gzip with Content-Length, 352 kB', '/gzip-big')
  await whole('gzip, chunked', '/gzip-chunked')
  await whole('chunked', '/chunked')
  await whole('no length, ends with the connection', '/close')
  await whole('redirect', '/redirect', undefined, (res) => res.redirected && res.url === B + '/identity?from=redirect')
  // The page asking for gzip itself gets the compressed bytes as they are (no host decodes what the page negotiated).
  try {
    const res = await fetch(B + '/gzip', { headers: { 'accept-encoding': 'gzip' } }); const u8 = new Uint8Array(await res.arrayBuffer())
    check('gzip the page asked for', res.status === 200 && u8.length > 0, `${u8.length} bytes, x-wire-length=${res.headers.get('x-wire-length')} x-body-length=${res.headers.get('x-body-length')} content-length=${res.headers.get('content-length')} content-encoding=${res.headers.get('content-encoding')}`)
  } catch (e) { check('gzip the page asked for', false, `${e?.name}: ${e?.message}`) }

  for (const s of [204, 304]) {
    try { const res = await fetch(B + '/' + s); const u8 = new Uint8Array(await res.arrayBuffer()); check(String(s), res.status === s && u8.length === 0, `${res.status}, ${u8.length} bytes, content-length=${res.headers.get('content-length')}`) }
    catch (e) { check(String(s), false, `${e?.name}: ${e?.message}`) }
  }
  try { const res = await fetch(B + '/identity', { method: 'HEAD' }); const u8 = new Uint8Array(await res.arrayBuffer()); check('HEAD', res.status === 200 && u8.length === 0 && res.headers.get('content-length') === res.headers.get('x-body-length'), `${res.status}, ${u8.length} bytes, content-length=${res.headers.get('content-length')}`) }
  catch (e) { check('HEAD', false, `${e?.name}: ${e?.message}`) }
  try { const res = await fetch(B + '/404'); const t = await res.text(); check('404 with a body', res.status === 404 && !res.ok && t === 'nothing here\n', `${res.status} ${JSON.stringify(t)}`) }
  catch (e) { check('404 with a body', false, `${e?.name}: ${e?.message}`) }

  await cut('cut short of Content-Length rejects', '/short')
  await cut('cut short by a reset rejects', '/short-reset')
  await cut('cut short after 200 kB rejects', '/short-big')
  await cut('gzip cut short rejects', '/short-gzip')
  await cut('chunked without its last chunk rejects', '/short-chunked')

  // A Request with a stream body, passed on with an init: the server must get the bytes.
  try {
    const text = 'stream body ' + 'x'.repeat(5000) + ' end'
    const req = new Request(B + '/echo', { method: 'POST', body: streamOf(text.slice(0, 2000), text.slice(2000)), headers: { 'content-type': 'text/plain' }, duplex: 'half' })
    const ac = new AbortController()
    const got = await (await fetch(req, { signal: ac.signal })).json()
    check('POST of a stream body through fetch(request, { signal })', got.method === 'POST' && got.length === text.length && got.sum === bodySum(new TextEncoder().encode(text)) && req.bodyUsed, `server got ${got.method} ${got.length} of ${text.length} bytes, content-type=${got.contentType}, request.bodyUsed=${req.bodyUsed}`)
  } catch (e) { check('POST of a stream body through fetch(request, { signal })', false, `${e?.name}: ${e?.message}`) }
  try {
    const req = new Request(B + '/echo', { method: 'PUT', body: '{"n":42}', headers: { 'content-type': 'application/json' } })
    const got = await (await fetch(req, { headers: { 'content-type': 'application/json', 'x-extra': 'yes' } })).json()
    check('PUT of a string body through fetch(request, { headers })', got.method === 'PUT' && got.text === '{"n":42}' && got.extra === 'yes', JSON.stringify(got))
    let again; try { await fetch(req, { headers: {} }); again = 'resolved' } catch (e) { again = e.name }
    let twice; try { await fetch(req, { signal: new AbortController().signal }); twice = 'resolved' } catch (e) { twice = e.name }
    check('a Request whose body went out cannot be sent again', twice === 'TypeError', `fetch(request, {}) ${again}; fetch(request, { signal }) ${twice}`)
  } catch (e) { check('PUT of a string body through fetch(request, { headers })', false, `${e?.name}: ${e?.message}`) }

  // Abort in flight: the server is still sending (1.5 s) when the signal fires at 300 ms. The fetch rejects then; the
  // transfer itself is not cancelled, and its late answer changes nothing.
  {
    const ac = new AbortController(); let settled = 0; const t0 = performance.now()
    const p = fetch(B + '/slow', { signal: ac.signal }); p.then(() => settled++, () => settled++)
    setTimeout(() => ac.abort(), 300)
    let how; try { const res = await p; how = `resolved ${res.status}` } catch (e) { how = e.name }
    const dt = performance.now() - t0
    check('abort in flight rejects with AbortError', how === 'AbortError' && dt >= 250 && dt < 1000, `${how} after ${dt.toFixed(0)} ms`)
    let done = 0; for (let i = 0; i < 40 && !done; i++) { await wait(100); done = (await (await fetch(B + '/stats')).json()).slowDone - stats0.slowDone }
    await wait(300)
    check('the late answer of the aborted fetch is ignored', settled === 1 && unhandled === 0, `the server ${done ? 'sent its last byte' : 'did not finish (the transfer was cut)'} ${(performance.now() - t0).toFixed(0)} ms after the start; settled ${settled} time(s), ${unhandled} unhandled rejection(s)`)
  }
  {
    const ac = new AbortController(); const reason = new Error('my reason'); let how
    const p = fetch(B + '/slow?ms=400', { signal: ac.signal }); setTimeout(() => ac.abort(reason), 100)
    try { await p; how = 'resolved' } catch (e) { how = e === reason ? 'the reason' : e.name }
    check('abort with a reason rejects with it', how === 'the reason', how)
    const aborted = new AbortController(); aborted.abort()
    try { await fetch(B + '/identity', { signal: aborted.signal }); how = 'resolved' } catch (e) { how = e.name }
    check('a signal aborted before the fetch', how === 'AbortError', how)
  }
  // Abort after the answer: nothing happens, the body is still there.
  try {
    const ac = new AbortController(); const res = await fetch(B + '/identity', { signal: ac.signal })
    ac.abort(); await wait(50)
    const u8 = new Uint8Array(await res.arrayBuffer()); ac.abort(); await wait(50)
    check('abort after completion does nothing', res.status === 200 && u8.length === +res.headers.get('x-body-length') && unhandled === 0, `${u8.length} bytes read after abort(), ${unhandled} unhandled rejection(s)`)
  } catch (e) { check('abort after completion does nothing', false, `${e?.name}: ${e?.message}`) }

  // The open internet, when there is one: HTTPS sites as they really answer. Not counted when one cannot be reached
  // (offline, or a certificate the device does not trust); a body that arrives wrong is.
  for (const [url, has] of [['https://example.com/', /Example Domain/], ['https://cdn.jsdelivr.net/npm/three@0.160.0/package.json', /"name": "three"/]]) {
    try { const res = await fetch(url); const t = await res.text(); check(url, res.status === 200 && has.test(t), `${res.status}, ${t.length} chars, content-length=${res.headers.get('content-length')} content-encoding=${res.headers.get('content-encoding')}`) }
    catch (e) { log(`skipped ${url} (${e?.message})`) }
  }
}

try { await run() } catch (e) { check('run', false, String(e?.stack ?? e)) }
const ok = results.length > 0 && results.every(Boolean)
log(`PASS ${results.filter(Boolean).length}/${results.length}`)
log(ok ? 'READY' : `FAILED: ${failed.join('; ')}`)
