import test from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installFetch } from '../src/fetch/index.js'

function sandbox(over) {
  const g = Object.create(null)
  g.__native = fakeNative(over)
  g.Promise = Promise
  g.WebAssembly = Object.create(globalThis.WebAssembly)
  installCore(g)
  installFetch(g)
  return g
}

test('fetch rejects with TypeError on mid-body timeout, reset or truncation error', async () => {
  for (const err of [
    'java.net.SocketTimeoutException: Read timed out',
    'java.net.SocketException: Connection reset',
    'truncated body: got 400 of 1000 bytes',
  ]) {
    const g = sandbox({
      net: { fetch: (_m, _u, _h, _b, cb) => cb(0, '', [], new ArrayBuffer(0), err) },
    })
    await assert.rejects(
      g.fetch('https://example.com/assets/game.js'),
      (e) => e instanceof TypeError && e.message.includes(err),
    )
  }
})

test('fetch(url, { signal }) rejects with AbortError when aborted after starting and drops late native reply', async () => {
  let pendingCb = null
  const logs = []
  const g = sandbox({
    log: (_lvl, msg) => logs.push(msg),
    net: { fetch: (_m, _u, _h, _b, cb) => { pendingCb = cb } },
  })
  const ac = new g.AbortController()
  const p = g.fetch('https://example.com/assets/game.js', { signal: ac.signal })
  assert.equal(typeof pendingCb, 'function', 'native request started before abort')

  ac.abort()
  await assert.rejects(p, (e) => e?.name === 'AbortError')

  // Native request later finishes with 200 or error: must be silently ignored.
  pendingCb(200, 'OK', [['content-type', 'text/plain']], new TextEncoder().encode('late').buffer, null)
  pendingCb(0, '', [], new ArrayBuffer(0), 'late error')
  assert.equal(logs.length, 0)
})

test('fetch(url, { signal }) rejects with AbortError when already aborted without starting native request', async () => {
  let calls = 0
  const g = sandbox({
    net: { fetch: () => { calls++ } },
  })
  const ac = new g.AbortController()
  ac.abort()
  await assert.rejects(
    g.fetch('https://example.com/assets/game.js', { signal: ac.signal }),
    (e) => e?.name === 'AbortError',
  )
  assert.equal(calls, 0)
})

test('fetch(Request, { signal }) honours init.signal', async () => {
  let pendingCb = null
  const g = sandbox({
    net: { fetch: (_m, _u, _h, _b, cb) => { pendingCb = cb } },
  })
  const req = new g.Request('https://example.com/assets/game.js')
  const ac = new g.AbortController()
  const p = g.fetch(req, { signal: ac.signal })
  assert.equal(typeof pendingCb, 'function')
  ac.abort()
  await assert.rejects(p, (e) => e?.name === 'AbortError')
})

test('fetch removes its abort listener once settled', async () => {
  let removed = 0
  let pendingCb = null
  const g = sandbox({
    net: { fetch: (_m, _u, _h, _b, cb) => { pendingCb = cb } },
  })
  const ac = new g.AbortController()
  const origRemove = ac.signal.removeEventListener.bind(ac.signal)
  ac.signal.removeEventListener = (type, fn, opts) => {
    if (type === 'abort') removed++
    return origRemove(type, fn, opts)
  }
  const p = g.fetch('https://example.com/assets/game.js', { signal: ac.signal })
  pendingCb(200, 'OK', [], new TextEncoder().encode('ok').buffer, null)
  const res = await p
  assert.equal(res.status, 200)
  assert.equal(await res.text(), 'ok')
  assert.equal(removed, 1)
})

test('fetch propagates custom abort reason', async () => {
  const g = sandbox({
    net: { fetch: () => {} },
  })
  const ac = new g.AbortController()
  const p = g.fetch('https://example.com/assets/game.js', { signal: ac.signal })
  const reason = new g.DOMException('timed out', 'TimeoutError')
  ac.abort(reason)
  await assert.rejects(p, (e) => e === reason && e.name === 'TimeoutError')
})

// fetch(request, init) wraps the Request in a new one; the body has to come along, whatever it is made of.
const streamOf = (g, ...chunks) => new g.ReadableStream({ start: (c) => { for (const s of chunks) c.enqueue(new TextEncoder().encode(s)); c.close() } })
const sent = (g) => { const calls = []; g.__native.net.fetch = (m, u, h, b, cb) => { calls.push({ method: m, url: u, headers: h, body: b == null ? null : new TextDecoder().decode(new Uint8Array(b)), cb }) }; return calls }

test('fetch(Request with a stream body, { signal }) sends the stream', async () => {
  const g = sandbox(); const calls = sent(g)
  const req = new g.Request('https://example.com/api', { method: 'POST', body: streamOf(g, 'hello ', 'stream'), duplex: 'half' })
  const ac = new g.AbortController()
  const p = g.fetch(req, { signal: ac.signal })
  await new Promise((r) => setTimeout(r, 10))
  assert.equal(calls.length, 1, 'the native request started')
  assert.equal(calls[0].method, 'POST')
  assert.equal(calls[0].body, 'hello stream')
  assert.equal(req.bodyUsed, true, 'the Request passed in gave its body away')
  calls[0].cb(200, 'OK', [], new TextEncoder().encode('ok').buffer, null)
  assert.equal(await (await p).text(), 'ok')
})

test('fetch(Request with a bytes body, { headers }) sends the body and the init headers', async () => {
  const g = sandbox(); const calls = sent(g)
  const req = new g.Request('https://example.com/api', { method: 'PUT', body: '{"a":1}', headers: { 'content-type': 'application/json' } })
  g.fetch(req, { headers: { 'x-extra': '1' } })
  await new Promise((r) => setTimeout(r, 10))
  assert.equal(calls[0].method, 'PUT')
  assert.equal(calls[0].body, '{"a":1}')
  assert.deepEqual(calls[0].headers, [['x-extra', '1']])
  assert.equal(req.bodyUsed, true)
})

test('fetch(Request whose body was read, init) rejects with a TypeError and sends nothing', async () => {
  let calls = 0
  const g = sandbox({ net: { fetch: (_m, _u, _h, _b, cb) => { calls++; cb(200, 'OK', [], new ArrayBuffer(0), null) } } })
  for (const body of ['bytes', streamOf(g, 'stream')]) {
    const req = new g.Request('https://example.com/api', { method: 'POST', body })
    assert.equal(await req.text(), typeof body === 'string' ? 'bytes' : 'stream')
    const p = g.fetch(req, { signal: new g.AbortController().signal })
    assert.ok(p instanceof Promise, 'a rejection, not a throw')
    await assert.rejects(p, TypeError)
    await assert.rejects(g.fetch(req), TypeError)
  }
  assert.equal(calls, 0)
})

test('fetch(Request, { body }) sends the new body and leaves the Request unused', async () => {
  const g = sandbox(); const calls = sent(g)
  const req = new g.Request('https://example.com/api', { method: 'POST', body: streamOf(g, 'old') })
  g.fetch(req, { body: 'new' })
  await new Promise((r) => setTimeout(r, 10))
  assert.equal(calls[0].body, 'new')
  assert.equal(req.bodyUsed, false)
  assert.equal(await req.text(), 'old')
})

test('new Request(request) takes a stream body over; a locked or used one throws', async () => {
  const g = sandbox()
  const a = new g.Request('https://example.com/api', { method: 'POST', body: streamOf(g, 'one', 'two') })
  const b = new g.Request(a)
  assert.equal(a.bodyUsed, true)
  assert.equal(b.bodyUsed, false)
  assert.equal(await b.text(), 'onetwo')
  assert.throws(() => new g.Request(a), TypeError)
  assert.throws(() => new g.Request(b), TypeError)
  const locked = new g.Request('https://example.com/api', { method: 'POST', body: streamOf(g, 'x') })
  locked.body.getReader()
  assert.throws(() => new g.Request(locked), TypeError)
  const none = new g.Request('https://example.com/api')
  assert.equal(new g.Request(none).bodyUsed, false)
  assert.equal(none.bodyUsed, false, 'no body, nothing used')
})

test('Request.clone() gives both a stream body; a used Request does not clone', async () => {
  const g = sandbox()
  const a = new g.Request('https://example.com/api', { method: 'POST', body: streamOf(g, 'tee', 'd'), headers: { 'x-a': '1' } })
  const b = a.clone()
  assert.equal(b.method, 'POST')
  assert.equal(b.headers.get('x-a'), '1')
  assert.equal(a.bodyUsed, false)
  assert.equal(await b.text(), 'teed')
  assert.equal(await a.text(), 'teed')
  assert.throws(() => a.clone(), TypeError)
  const bytes = new g.Request('https://example.com/api', { method: 'POST', body: 'abc' })
  const copy = bytes.clone()
  assert.equal(await copy.text(), 'abc')
  assert.equal(bytes.bodyUsed, false)
  assert.equal(await bytes.text(), 'abc')
})

test('fetch of a URL that does not parse rejects', async () => {
  let calls = 0
  const g = sandbox({ net: { fetch: () => { calls++ } } })
  const p = g.fetch('http://')
  assert.ok(p instanceof Promise, 'a rejection, not a throw')
  await assert.rejects(p, TypeError)
  assert.equal(calls, 0)
})
