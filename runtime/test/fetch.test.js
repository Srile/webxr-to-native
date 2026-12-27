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
