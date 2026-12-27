// WebXR Layers' quad, cylinder and equirect layers over native compositor layers (runtime/src/webxr/layers.js): IWER's
// content layers with this host's side of their contract under them, and the host's own equirect layer.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { harness, flush } from './webxr-fake.test.js'
import { LAYER_STRIDE as STRIDE, FLAG_BLEND, FLAG_REDRAWN, FLAG_UNLISTED } from '../src/webxr/layers.js'

const GL_RGBA8 = 0x8058, GL_SRGB8_ALPHA8 = 0x8C43
// The fake native side: records what the runtime asks for, in order.
function layerNative(caps = { equirectLayers: true, quadLayers: true, cylinderLayers: true }) {
  const n = { created: [], cleared: [], destroyed: [], orders: [], nextTexture: 500, refuse: false }
  const over = {
    capsResult: { passthrough: false, scene: false, capture: false, hands: true, ...caps },
    layerCreate(kind, w, h, isStatic, arraySize, format, textureArray) {
      if (n.refuse) return null
      n.created.push({ kind, w, h, isStatic, arraySize, format, textureArray })
      return { id: n.created.length, texture: n.nextTexture++ }
    },
    layerClear(id) { n.cleared.push(id) },
    layerDestroy(id) { n.destroyed.push(id) },
    setLayers(buf, count) { n.orders.push({ count, words: Array.from(buf.subarray(0, count * STRIDE)) }) },
  }
  return { n, over }
}
const fakeGL = () => ({ RGBA8: GL_RGBA8, DEPTH_COMPONENT24: 0x81A6, getContextAttributes: () => ({ antialias: true, depth: true, stencil: false, alpha: true, xrCompatible: true }) })
function open(caps) {
  const textures = new Map()
  const { n, over } = layerNative(caps)
  const h = harness({}, over)
  h.g.__hostWrapTexture = (name) => { let t = textures.get(name); if (!t) { t = { _name: name, _ifmt: 0 }; textures.set(name, t) } return t }
  const released = []
  h.g.__hostGL = () => ({ ...fakeGL(), _release(kind, t) { released.push(t._name); t._name = 0 } })
  let suspended = 0
  h.g.__hostSuspendFlatFrames = () => { suspended++ }
  return { h, n, released, suspended: () => suspended }
}
// Runs one frame whose XR callback is fn(frame).
function frame(h, s, fn) { let ran = false; s.requestAnimationFrame((t, f) => { ran = true; fn && fn(f) }); h.tick(); assert.ok(ran) }
const entry = (o, i) => o.words.slice(i * STRIDE, (i + 1) * STRIDE)
const near = (a, b, eps = 1e-5) => Math.abs(a - b) < eps

test('without native compositor layers (host.json xr.layers off) the page sees what it saw before', async () => {
  const hasOwn = (proto, m) => Object.prototype.hasOwnProperty.call(proto, m)
  for (const o of [open({ equirectLayers: false, quadLayers: false, cylinderLayers: false }), { h: harness() }]) {   // caps off; an older native side
    const { h } = o
    assert.ok(!('createEquirectLayer' in h.g.XRWebGLBinding.prototype))
    assert.equal(h.g.XREquirectLayer, undefined)
    assert.equal(h.ctx.backend.getLayerColorTexture, undefined)
    assert.equal(h.ctx.backend.submitLayers, undefined)
    const s = await h.session()
    const binding = new h.g.XRWebGLBinding(s, fakeGL())
    const space = await s.requestReferenceSpace('local')
    // IWER's own answer for a host that presents no such layers (three.js falls back on it)
    assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
    assert.throws(() => binding.createCylinderLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
    const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
    s.updateRenderState({ layers: [proj] })
    frame(h, s); frame(h, s)
    if (o.n) assert.equal(o.n.orders.length, 0)
  }
  const all = open()
  assert.ok(hasOwn(all.h.g.XRWebGLBinding.prototype, 'createEquirectLayer'))
  assert.equal(typeof all.h.g.XREquirectLayer, 'function')
  assert.equal(typeof all.h.ctx.backend.getLayerColorTexture, 'function')
})

test('a quad layer: one native layer and one texture for its life, shown from the frame after it was drawn', async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  s.updateRenderState({ layers: [proj] })
  const space = await s.requestReferenceSpace('local')
  frame(h, s)
  assert.equal(n.orders.length, 0)   // the projection layer alone is native's default: nothing is sent
  let quad = null, tex = null
  frame(h, s, (f) => {
    quad = binding.createQuadLayer({ space, viewPixelWidth: 1024, viewPixelHeight: 512, width: 0.8, height: 0.4, transform: new h.g.XRRigidTransform({ x: 1, y: 2, z: -3 }) })
    assert.ok(quad instanceof h.g.XRQuadLayer); assert.ok(quad instanceof h.g.XRCompositionLayer)
    assert.equal(quad.needsRedraw, true); assert.equal(quad.layout, 'mono')
    assert.equal(quad.blendTextureSourceAlpha, true)          // the WebXR Layers default
    const sub = binding.getSubImage(quad, f)
    tex = sub.colorTexture
    assert.equal(tex._name, 500); assert.equal(tex._ifmt, GL_RGBA8); assert.equal(tex._hostOwned, true)
    assert.equal(sub.colorTextureWidth, 1024); assert.equal(sub.colorTextureHeight, 512); assert.equal(sub.imageIndex, 0)
    assert.deepEqual([sub.viewport.x, sub.viewport.y, sub.viewport.width, sub.viewport.height], [0, 0, 1024, 512])
    assert.equal(binding.getSubImage(quad, f), sub)
    s.updateRenderState({ layers: [proj, quad] })
  })
  assert.deepEqual(n.created, [{ kind: 2, w: 1024, h: 512, isStatic: false, arraySize: 1, format: GL_RGBA8, textureArray: false }])
  assert.deepEqual(n.cleared, [1])   // cleared on the frame's first access, once, by native (not through the page's context)
  // drawn in this frame, in the session's list from the next: the picture goes into the swapchain, nothing is shown
  let o = n.orders.at(-1)
  assert.equal(o.count, 2)
  assert.equal(entry(o, 0)[0], 0)
  assert.equal(entry(o, 1)[0], 1); assert.equal(entry(o, 1)[2], FLAG_BLEND | FLAG_REDRAWN | FLAG_UNLISTED)
  frame(h, s)
  o = n.orders.at(-1)
  assert.equal(o.count, 2)
  const q = entry(o, 1)
  assert.equal(q[0], 1); assert.equal(q[1], 0); assert.equal(q[2], FLAG_BLEND)
  assert.equal(q[9], 1)                                       // identity orientation
  assert.ok(near(q[10], 1.6) && near(q[11], 0.8))             // WebXR half extents -> whole size
  assert.equal(q[14], 0)                                      // mono
  const sends = n.orders.length
  frame(h, s); frame(h, s)
  assert.equal(n.orders.length, sends)                        // nothing changed, nothing drawn: nothing sent
  // a move is sent without a redraw
  const x0 = q[3]
  quad.transform = new h.g.XRRigidTransform({ x: 2, y: 2, z: -3 })
  frame(h, s)
  assert.equal(n.orders.length, sends + 1)
  assert.ok(near(entry(n.orders.at(-1), 1)[3], x0 + 1)); assert.equal(entry(n.orders.at(-1), 1)[2], FLAG_BLEND)
  // every frame the page draws it is sent, the same texture each time
  for (let i = 0; i < 2; i++) {
    frame(h, s, (f) => { assert.equal(binding.getSubImage(quad, f).colorTexture, tex) })
    assert.equal(entry(n.orders.at(-1), 1)[2], FLAG_BLEND | FLAG_REDRAWN)
  }
  assert.equal(n.orders.length, sends + 3)
  assert.deepEqual(n.cleared, [1, 1, 1])
  assert.equal(n.created.length, 1)
  quad.blendTextureSourceAlpha = false
  frame(h, s)
  assert.equal(entry(n.orders.at(-1), 1)[2], 0)
})

test("the page's order is the compositor's: a layer listed under the projection layer stays under it", async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  // three.js: the quad and cylinder layers first, the projection layer last
  const cyl = binding.createCylinderLayer({ space, viewPixelWidth: 2048, viewPixelHeight: 256, radius: 6, centralAngle: Math.PI / 2, aspectRatio: 16 })
  const quad = binding.createQuadLayer({ space, viewPixelWidth: 512, viewPixelHeight: 512 })
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  s.updateRenderState({ layers: [cyl, quad, proj] })
  frame(h, s, (f) => { binding.getSubImage(cyl, f); binding.getSubImage(quad, f) })
  const o = n.orders.at(-1)
  assert.equal(o.count, 3)
  assert.deepEqual([entry(o, 0)[0], entry(o, 1)[0], entry(o, 2)[0]], [1, 2, 0])
  const c = entry(o, 0)
  assert.equal(c[2], FLAG_BLEND | FLAG_REDRAWN)
  assert.ok(near(c[10], 6) && near(c[11], Math.PI / 2) && near(c[12], 16))
  // a destroyed layer leaves the list; its native layer and its texture go
  const tex = n.created.length && h.g.__hostWrapTexture(500)
  cyl.destroy(); cyl.destroy()
  assert.deepEqual(n.destroyed, [1])
  assert.equal(tex._name, 0)
  frame(h, s, (f) => { assert.throws(() => binding.getSubImage(cyl, f), { name: 'InvalidStateError' }) })
  assert.deepEqual([n.orders.at(-1).count, entry(n.orders.at(-1), 0)[0], entry(n.orders.at(-1), 1)[0]], [2, 2, 0])
  // the projection layer alone again: native's default
  s.updateRenderState({ layers: [proj] })
  frame(h, s)
  assert.equal(n.orders.at(-1).count, 0)
})

test('an equirect layer made before any projection layer shows on its own; XR frames drive the page from then on', async () => {
  const { h, n, suspended } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  const eq = binding.createEquirectLayer({ space, viewPixelWidth: 4096, viewPixelHeight: 2048, isStatic: true })
  assert.equal(suspended(), 1)
  assert.equal(h.xr.begun, null)     // no projection swapchain was asked for
  assert.ok(eq instanceof h.g.XREquirectLayer); assert.ok(eq instanceof h.g.XRCompositionLayer); assert.ok(!(eq instanceof h.g.XRCylinderLayer))
  assert.deepEqual([eq.radius, eq.centralHorizontalAngle, eq.upperVerticalAngle, eq.lowerVerticalAngle], [0, Math.PI * 2, Math.PI / 2, -Math.PI / 2])
  assert.equal(eq.needsRedraw, true); assert.equal(eq.blendTextureSourceAlpha, true); assert.equal(eq.layout, 'mono')
  assert.deepEqual(n.created, [{ kind: 1, w: 4096, h: 2048, isStatic: true, arraySize: 1, format: GL_RGBA8, textureArray: false }])
  s.updateRenderState({ layers: [eq] })
  frame(h, s, (f) => { assert.equal(binding.getSubImage(eq, f).colorTexture._name, 500) })
  let o = n.orders.at(-1)
  assert.equal(o.count, 1)           // no projection layer in the list: native shows none
  const e = entry(o, 0)
  assert.equal(e[0], 1); assert.equal(e[2], FLAG_BLEND | FLAG_REDRAWN)
  assert.equal(e[10], 0); assert.ok(near(e[11], Math.PI * 2) && near(e[12], Math.PI / 2) && near(e[13], -Math.PI / 2))
  assert.equal(eq.needsRedraw, false)
  frame(h, s, (f) => { assert.throws(() => binding.getSubImage(eq, f), { name: 'InvalidStateError' }) })   // static: drawn once
  // its angles are attributes the page may change; the projection layer comes later, the layer stays
  eq.centralHorizontalAngle = Math.PI; eq.upperVerticalAngle = 0.5; eq.lowerVerticalAngle = -0.25; eq.radius = 10
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  assert.ok(h.xr.begun)
  s.updateRenderState({ layers: [proj, eq] })
  frame(h, s)
  o = n.orders.at(-1)
  assert.equal(o.count, 2)
  assert.deepEqual([entry(o, 0)[0], entry(o, 1)[0]], [0, 1])
  assert.ok(near(entry(o, 1)[10], 10) && near(entry(o, 1)[11], Math.PI) && near(entry(o, 1)[12], 0.5) && near(entry(o, 1)[13], -0.25))
  assert.equal(n.created.length, 1); assert.deepEqual(n.destroyed, [])
})

test('layouts, texture arrays, colour formats and clearOnAccess reach native as the page asked', async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  const lr = binding.createQuadLayer({ space, viewPixelWidth: 512, viewPixelHeight: 256, layout: 'stereo-left-right', colorFormat: GL_SRGB8_ALPHA8 })
  const tb = binding.createQuadLayer({ space, viewPixelWidth: 512, viewPixelHeight: 256, layout: 'stereo-top-bottom', clearOnAccess: false })
  const arr = binding.createEquirectLayer({ space, viewPixelWidth: 512, viewPixelHeight: 256, layout: 'stereo', textureType: 'texture-array' })
  const mono = binding.createCylinderLayer({ space, viewPixelWidth: 512, viewPixelHeight: 256, textureType: 'texture-array' })
  assert.deepEqual(n.created.map((c) => [c.kind, c.w, c.h, c.arraySize, c.format, c.textureArray]), [
    [2, 1024, 256, 1, GL_SRGB8_ALPHA8, false], [2, 512, 512, 1, GL_RGBA8, false], [1, 512, 256, 2, GL_RGBA8, true], [3, 512, 256, 1, GL_RGBA8, true]])
  assert.equal(h.g.__hostWrapTexture(500)._ifmt, GL_SRGB8_ALPHA8)
  s.updateRenderState({ layers: [proj, lr, tb, arr, mono] })
  frame(h, s, (f) => {
    const l = binding.getSubImage(lr, f, 'left'), r = binding.getSubImage(lr, f, 'right')
    assert.equal(l.colorTexture, r.colorTexture)
    assert.deepEqual([l.viewport.x, r.viewport.x, r.viewport.width], [0, 512, 512])
    assert.deepEqual([binding.getSubImage(tb, f, 'left').viewport.y, binding.getSubImage(tb, f, 'right').viewport.y], [256, 0])   // GL rows: the left eye's are the upper ones
    assert.deepEqual([binding.getSubImage(arr, f, 'left').imageIndex, binding.getSubImage(arr, f, 'right').imageIndex], [0, 1])
    binding.getSubImage(mono, f)
    assert.throws(() => binding.getSubImage(lr, f), TypeError)   // a stereo layer needs an eye
  })
  assert.deepEqual(n.cleared, [1, 3, 4])   // once per frame for both eyes; not the layer that turned clearOnAccess off
  const o = n.orders.at(-1)
  assert.equal(o.count, 5)
  assert.deepEqual([1, 2, 3, 4].map((i) => entry(o, i)[14]), [1, 2, 3, 0])
  // what cannot be had is refused before anything is made
  const made = n.created.length
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32, colorFormat: 0x881A }), { name: 'NotSupportedError' })   // RGBA16F
  assert.throws(() => binding.createQuadLayer({ viewPixelWidth: 64, viewPixelHeight: 32 }), TypeError)
  assert.throws(() => binding.createEquirectLayer({ space, viewPixelWidth: 0, viewPixelHeight: 32 }), TypeError)
  assert.throws(() => binding.createEquirectLayer(), TypeError)
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32, layout: 'stereo-top-bottom', textureType: 'texture-array' }), TypeError)   // an array's stereo is its layers
  assert.equal(n.created.length, made)
  n.refuse = true   // native refuses (too large, too many): IWER's OperationError
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'OperationError' })
})

test('a kind the runtime does not composite, and a session without the layers feature, are NotSupportedError', async () => {
  const { h, n } = open({ equirectLayers: false, quadLayers: true, cylinderLayers: false })
  assert.equal(typeof h.g.XRWebGLBinding.prototype.createEquirectLayer, 'function')   // there, and it says why not
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  assert.throws(() => binding.createEquirectLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
  assert.throws(() => binding.createCylinderLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
  assert.ok(binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }) instanceof h.g.XRQuadLayer)
  assert.equal(n.created.length, 1)
  await s.end(); await flush(); await flush()
  const all = open()
  const plain = await all.h.session({ optionalFeatures: ['local-floor'] })
  const b2 = new all.h.g.XRWebGLBinding(plain, fakeGL())
  const sp2 = await plain.requestReferenceSpace('local')
  assert.throws(() => b2.createQuadLayer({ space: sp2, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
  assert.throws(() => b2.createEquirectLayer({ space: sp2, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'NotSupportedError' })
  assert.equal(all.n.created.length, 0)
})

test('a layer whose pose is not a number is left out of the list; the others stay', async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  const a = binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 })
  const b = binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 })
  s.updateRenderState({ layers: [proj, a, b] })
  frame(h, s, (f) => { binding.getSubImage(a, f); binding.getSubImage(b, f) })
  frame(h, s)
  assert.equal(n.orders.at(-1).count, 3)
  a.transform = new h.g.XRRigidTransform({ x: NaN, y: 0, z: -1 })
  frame(h, s)
  let o = n.orders.at(-1)
  assert.deepEqual([o.count, entry(o, 0)[0], entry(o, 1)[0]], [2, 0, 2])
  assert.ok(o.words.every(Number.isFinite))
  a.transform = new h.g.XRRigidTransform({ x: 0, y: 0, z: -1 })
  frame(h, s)
  o = n.orders.at(-1)
  assert.deepEqual([o.count, entry(o, 1)[0], entry(o, 2)[0]], [3, 1, 2])
  // a size that is not a number reaches native as it is (native leaves the layer out: tests/layers_test.cpp)
  b.width = NaN
  frame(h, s)
  assert.ok(Number.isNaN(entry(n.orders.at(-1), 2)[10]))
})

test('the session ending takes its layers along; a new session starts with the default list', async () => {
  const { h, n, released } = open()
  let s = await h.session()
  let binding = new h.g.XRWebGLBinding(s, fakeGL())
  let proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  const space = await s.requestReferenceSpace('local')
  let eq = null
  frame(h, s, (f) => { eq = binding.createEquirectLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }); binding.getSubImage(eq, f); s.updateRenderState({ layers: [proj, eq] }) })
  frame(h, s)
  assert.equal(n.orders.at(-1).count, 2)
  await s.end(); await flush(); await flush()
  assert.equal(h.xr.ended, 1)                // native drops its layers with the page's session (__native.xr.end)
  assert.deepEqual(released, [500])          // the page's texture object is dead
  assert.equal(n.orders.at(-1).count, 0)
  assert.throws(() => binding.createEquirectLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'InvalidStateError' })
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), { name: 'InvalidStateError' })
  eq.destroy()                               // nothing left to do
  const sends = n.orders.length
  s = await h.session()
  binding = new h.g.XRWebGLBinding(s, fakeGL())
  proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  s.updateRenderState({ layers: [proj] })
  frame(h, s); frame(h, s)
  assert.equal(n.orders.length, sends)
  // and its own layers are listed as the first session's were
  const space2 = await s.requestReferenceSpace('local')
  const quad = binding.createQuadLayer({ space: space2, viewPixelWidth: 64, viewPixelHeight: 32 })
  s.updateRenderState({ layers: [proj, quad] })
  frame(h, s, (f) => { binding.getSubImage(quad, f) })
  assert.equal(n.orders.at(-1).count, 2)
})
