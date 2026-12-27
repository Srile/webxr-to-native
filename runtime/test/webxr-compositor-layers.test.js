// WebXR Layers' equirect, quad and cylinder layers over the native compositor layers (runtime/src/webxr/layers.js).
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { harness, flush } from './webxr-fake.test.js'

const STRIDE = 16
// The fake native side: records what the runtime asks for, in order.
function layerNative(caps = { equirectLayers: true, quadLayers: true, cylinderLayers: true }) {
  const n = { created: [], acquired: [], destroyed: [], orders: [], nextTexture: 500 }
  const over = {
    capsResult: { passthrough: false, scene: false, capture: false, hands: true, ...caps },
    layerCreate(kind, w, h, isStatic) { n.created.push({ kind, w, h, isStatic }); return n.created.length },
    layerAcquire(id) { n.acquired.push(id); return n.nextTexture++ },
    layerDestroy(id) { n.destroyed.push(id) },
    setLayers(buf, count) { n.orders.push({ count, words: Array.from(buf.subarray(0, count * STRIDE)) }) },
  }
  return { n, over }
}
const fakeGL = () => ({ RGBA8: 0x8058, DEPTH_COMPONENT24: 0x81A6, getContextAttributes: () => ({ antialias: true, depth: true, stencil: false, alpha: true, xrCompatible: true }) })
function open(caps) {
  const textures = new Map()
  const { n, over } = layerNative(caps)
  const h = harness({}, over)
  h.g.__hostWrapTexture = (name) => { let t = textures.get(name); if (!t) { t = { _name: name, _ifmt: 0 }; textures.set(name, t) } return t }
  const released = []
  h.g.__hostGL = () => ({ ...fakeGL(), _release(kind, t) { released.push(t._name); t._name = 0 } })
  return { h, n, released }
}
// Runs one frame whose XR callback is fn(frame).
function frame(h, s, fn) { let ran = false; s.requestAnimationFrame((t, f) => { ran = true; fn && fn(f) }); h.tick(); assert.ok(ran) }

test('the factories are installed on XRWebGLBinding only for the kinds the runtime composites', async () => {
  const hasOwn = (proto, m) => Object.prototype.hasOwnProperty.call(proto, m)
  const all = open()
  for (const m of ['createEquirectLayer', 'createQuadLayer', 'createCylinderLayer', 'getSubImage']) assert.ok(hasOwn(all.h.g.XRWebGLBinding.prototype, m), m)
  const none = open({ equirectLayers: false, quadLayers: false, cylinderLayers: false })
  for (const m of ['createEquirectLayer', 'createQuadLayer', 'createCylinderLayer', 'getSubImage']) assert.ok(!hasOwn(none.h.g.XRWebGLBinding.prototype, m), m)
  assert.ok(!('createEquirectLayer' in none.h.g.XRWebGLBinding.prototype))
  // Inherited IWER createQuadLayer throws NotSupportedError when the host reports quadLayers: false.
  const sNone = await none.h.session()
  const bNone = new none.h.g.XRWebGLBinding(sNone, fakeGL())
  const spNone = await sNone.requestReferenceSpace('local')
  assert.throws(() => bNone.createQuadLayer({ space: spNone, viewPixelWidth: 64, viewPixelHeight: 32 }), /NotSupportedError|content layers|not supported/i)
  const quad = open({ equirectLayers: false, quadLayers: true, cylinderLayers: false })
  assert.ok(!hasOwn(quad.h.g.XRWebGLBinding.prototype, 'createEquirectLayer'))
  assert.ok(hasOwn(quad.h.g.XRWebGLBinding.prototype, 'createQuadLayer'))
  // an older native side (no layerCreate): nothing is installed
  const h = harness()
  assert.ok(!hasOwn(h.g.XRWebGLBinding.prototype, 'createEquirectLayer'))
  assert.ok(!hasOwn(h.g.XRWebGLBinding.prototype, 'createQuadLayer'))
})

test('a static equirect layer: one swapchain, one upload, listed over the projection layer from the frame that made it', async () => {
  const { h, n } = open()
  const s = await h.session()
  const gl = fakeGL()
  const binding = new h.g.XRWebGLBinding(s, gl)
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  s.updateRenderState({ layers: [proj] })
  const space = await s.requestReferenceSpace('local')
  frame(h, s)
  assert.equal(n.orders.length, 0)   // the projection layer alone is native's default: nothing is sent
  let eq = null, tex = null
  frame(h, s, (f) => {
    eq = binding.createEquirectLayer({ space, viewPixelWidth: 4096, viewPixelHeight: 2048, layout: 'mono', isStatic: true, centralHorizontalAngle: Math.PI * 2, upperVerticalAngle: Math.PI / 2, lowerVerticalAngle: -Math.PI / 2, radius: 0 })
    assert.ok(eq instanceof h.g.XREquirectLayer); assert.ok(eq instanceof h.g.XRCompositionLayer)
    assert.equal(eq.needsRedraw, true); assert.equal(eq.isStatic, true); assert.equal(eq.layout, 'mono')
    const sub = binding.getSubImage(eq, f)
    tex = sub.colorTexture
    assert.equal(tex._name, 500); assert.equal(tex._ifmt, 0x8C43)
    assert.equal(sub.colorTextureWidth, 4096); assert.equal(sub.colorTextureHeight, 2048); assert.equal(sub.imageIndex, 0)
    assert.deepEqual([sub.viewport.x, sub.viewport.y, sub.viewport.width, sub.viewport.height], [0, 0, 4096, 2048])
    assert.equal(binding.getSubImage(eq, f), sub)          // the same frame: the same image, no second acquire
    assert.equal(eq.needsRedraw, false)
    s.updateRenderState({ layers: [proj, eq] })
  })
  assert.deepEqual(n.created, [{ kind: 1, w: 4096, h: 2048, isStatic: true }])
  assert.deepEqual(n.acquired, [1])
  assert.equal(n.orders.length, 1)   // the list set in this frame is submitted with this frame
  assert.equal(s.renderState.layers.length, 1)   // (the session's render state itself changes as the next frame starts)
  frame(h, s, (f) => { assert.throws(() => binding.getSubImage(eq, f), /static layer/) })
  assert.equal(s.renderState.layers.length, 2)
  assert.equal(n.orders.length, 1)
  const o = n.orders[0]
  assert.equal(o.count, 2)
  assert.equal(o.words[0], 0)                       // the projection layer first (under)
  const e = o.words.slice(STRIDE)
  assert.equal(e[0], 1); assert.equal(e[1], 0); assert.equal(e[2], 0)
  assert.equal(e[9], 1)                             // identity orientation
  assert.equal(e[10], 0); assert.ok(Math.abs(e[11] - Math.PI * 2) < 1e-5); assert.ok(Math.abs(e[12] - Math.PI / 2) < 1e-5); assert.ok(Math.abs(e[13] + Math.PI / 2) < 1e-5)
  frame(h, s)
  assert.equal(n.orders.length, 1)   // nothing changed: nothing sent
  // removed from the list, then destroyed
  s.updateRenderState({ layers: [proj] })
  assert.equal(n.orders.at(-1).count, 2)
  frame(h, s)
  assert.equal(n.orders.at(-1).count, 0)
  eq.destroy(); eq.destroy()
  assert.deepEqual(n.destroyed, [1])
  assert.equal(tex._name, 0)
  frame(h, s, (f) => { assert.throws(() => binding.getSubImage(eq, f), /destroyed/) })
})

test('a destroyed layer still in the list is dropped from the order; a transform change is sent without an upload', async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  const space = await s.requestReferenceSpace('local')
  let quad = null, cyl = null
  s.updateRenderState({ layers: [proj] })
  frame(h, s, (f) => {
    quad = binding.createQuadLayer({ space, viewPixelWidth: 1024, viewPixelHeight: 512, width: 0.8, height: 0.4, transform: new h.g.XRRigidTransform({ x: 1, y: 2, z: -3 }) })
    cyl = binding.createCylinderLayer({ space, viewPixelWidth: 2048, viewPixelHeight: 256, radius: 6, centralAngle: Math.PI * 2, aspectRatio: 16, blendTextureSourceAlpha: true })
    binding.getSubImage(quad, f); binding.getSubImage(cyl, f)
    s.updateRenderState({ layers: [cyl, proj, quad] })
  })
  let o = n.orders.at(-1)
  assert.equal(o.count, 3)
  assert.deepEqual([o.words[0], o.words[STRIDE], o.words[2 * STRIDE]], [2, 0, 1])   // the page's order, back to front
  assert.equal(o.words[2], 1)                                                        // the cylinder blends by its alpha
  const q = o.words.slice(2 * STRIDE)
  assert.ok(Math.abs(q[10] - 1.6) < 1e-6 && Math.abs(q[11] - 0.8) < 1e-6)            // WebXR half extents -> whole size
  // the quad's position: the local space's origin in the base space plus the transform
  const base = q.slice(3, 6)
  quad.transform = new h.g.XRRigidTransform({ x: 2, y: 2, z: -3 })
  frame(h, s)
  o = n.orders.at(-1)
  assert.ok(Math.abs(o.words[2 * STRIDE + 3] - base[0] - 1) < 1e-5)
  assert.deepEqual(n.acquired, [1, 2])   // no new image for a move
  // a layer that is not static gives a new image in a later frame
  frame(h, s, (f) => { const sub = binding.getSubImage(quad, f); assert.equal(sub.colorTexture._name, 502) })
  cyl.destroy()
  frame(h, s)
  o = n.orders.at(-1)
  assert.equal(o.count, 2)
  assert.deepEqual([o.words[0], o.words[STRIDE]], [0, 1])
})

test('the session ending kills its layers; a new session starts with the default order', async () => {
  const { h, n, released } = open()
  let s = await h.session()
  let binding = new h.g.XRWebGLBinding(s, fakeGL())
  let proj = binding.createProjectionLayer({ textureType: 'texture-array' })
  const space = await s.requestReferenceSpace('local')
  let eq = null
  frame(h, s, (f) => { eq = binding.createEquirectLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }); binding.getSubImage(eq, f); s.updateRenderState({ layers: [proj, eq] }) })
  assert.equal(n.orders.at(-1).count, 2)
  await s.end(); await flush(); await flush()
  assert.equal(eq.needsRedraw, false)
  assert.deepEqual(released, [500])
  assert.deepEqual(n.destroyed, [])   // native drops them with the session's swapchain
  assert.throws(() => binding.createEquirectLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 }), /ended/)
})

test('bad arguments are refused before anything is created', async () => {
  const { h, n } = open()
  const s = await h.session()
  const binding = new h.g.XRWebGLBinding(s, fakeGL())
  const space = await s.requestReferenceSpace('local')
  assert.throws(() => binding.createEquirectLayer({ viewPixelWidth: 64, viewPixelHeight: 32 }), TypeError)
  assert.throws(() => binding.createEquirectLayer({ space, viewPixelWidth: 0, viewPixelHeight: 32 }), TypeError)
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32, layout: 'stereo' }), /mono/)
  assert.throws(() => binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32, textureType: 'texture-array' }), /texture/)
  assert.equal(n.created.length, 0)
  const quad = binding.createQuadLayer({ space, viewPixelWidth: 64, viewPixelHeight: 32 })
  assert.throws(() => binding.getSubImage(quad, {}), /within an XR frame/)
})
