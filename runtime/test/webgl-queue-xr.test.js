// The XR swapchain image taken off a page's framebuffer with the GL thread on (host.json gl.thread): the context's
// calls are recorded into the ring, and the bound framebuffer comes from the recorded bindings, not from GL. In its
// own file: once a ring is installed the generated methods stay queued for the rest of the process.
// webgl.test.js has the same checks with the GL thread off; apps/hello-detach is the headset side.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { install } from '../src/webgl/index.js'
import { GL } from '../src/webgl/constants.gen.js'
import { OPS } from '../src/webgl/queue.gen.js'
import { fakeGL } from './webgl-fake-gl.js'
import { fakeNative } from './fake-native.js'

const BASE = 64, PW = 2, LIMIT = 1, CAP = 1 << 16
const LENGTH = { bindFramebuffer: 3, flush: 1, framebufferTexture2D: 6, framebufferTextureLayer: 6, framebufferRenderbuffer: 5, deleteFramebuffer: 2,
  framebufferTextureMultiviewOVR: 7, framebufferTextureMultisampleMultiviewOVR: 8, framebufferTexture2DMultisampleEXT: 7 }
const NAME = Object.fromEntries(Object.entries(OPS).map(([k, v]) => [v, k]))
const XR_IMAGE = 0x7FFF0001  // the name a pipelined frame gives the page (host/gl/webgl_bind.h kXrImage)

function queuedHost(renderer) {
  const gl = fakeGL({ renderer, namePools: true })
  gl.queue = new ArrayBuffer((BASE + CAP) * 4)
  const I = new Int32Array(gl.queue); I[LIMIT] = CAP - 1
  gl.glqReserve = () => { throw new Error('the test ring is full') }; gl.glqWake = () => {}
  gl.glqSaveFb = () => {}; gl.glqRestoreFb = () => {}
  const cleared = []
  gl.clearFrame = (f) => cleared.push(f)
  const g = { __native: fakeNative({ gl }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 64, height: 64 }, {})
  // the commands `fn` records, in order, as [name, ...words]; and what it asked of GL directly meanwhile
  const queued = (fn) => {
    let o = I[PW]; gl.calls.length = 0
    fn()
    const out = []
    while (o < I[PW]) {
      const name = NAME[I[BASE + o]], n = LENGTH[name]
      if (!n) throw new Error('a command the test does not know: ' + (name || I[BASE + o]))
      out.push([name, ...I.subarray(BASE + o + 1, BASE + o + n)]); o += n
    }
    return out
  }
  return { g, gl, ctx, queued, cleared }
}
const FBT = GL.FRAMEBUFFER, C0 = GL.COLOR_ATTACHMENT0

test('with the GL thread on, on Adreno: the flush is queued right ahead of the detach, the bound framebuffer is not asked of GL, and the records follow as with it off', () => {
  const { g, gl, ctx, queued, cleared } = queuedHost('Adreno (TM) 740')
  const tex = g.__hostOpaqueTexture(() => XR_IMAGE)
  const fbo = ctx.createFramebuffer(), other = ctx.createFramebuffer(), own = ctx.createTexture()
  ctx.bindFramebuffer(FBT, other); ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, own, 0)
  ctx.bindFramebuffer(FBT, fbo)
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, tex, 0)), [['framebufferTexture2D', FBT, C0, ctx.TEXTURE_2D, XR_IMAGE, 0]])
  assert.equal(tex._attachments.length, 1); assert.equal(tex._attachments[0].fbo, fbo._name)
  // null in the same call, framebufferRenderbuffer(null), a deleted texture
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, null, 0)), [['flush'], ['framebufferTexture2D', FBT, C0, ctx.TEXTURE_2D, 0, 0]])
  assert.deepEqual(gl.calls, [], 'no round trip to the GL thread for it')
  assert.deepEqual(queued(() => ctx.framebufferRenderbuffer(FBT, C0, ctx.RENDERBUFFER, null)), [['flush'], ['framebufferRenderbuffer', FBT, C0, ctx.RENDERBUFFER, 0]])
  const dead = ctx.createTexture(); ctx.deleteTexture(dead)
  assert.deepEqual(queued(() => ctx.framebufferTextureLayer(FBT, C0, dead, 0, 0)), [['flush'], ['framebufferTextureLayer', FBT, C0, 0, 0, 0]])
  assert.equal(tex._attachments.length, 1, 'the record stays through a detach')
  // a pipelined frame: the name never changes, so the host re-attaches each acquired image (g_xrAttach), and the
  // frame-start clear comes from this record
  assert.deepEqual(queued(() => { ctx._reattachOpaque(tex); ctx._reattachOpaque(tex) }).filter(c => c[0] !== 'bindFramebuffer').length, 1, 'attached once, then the name holds')
  ctx._clearOpaque(tex, 0)
  assert.deepEqual(cleared, [fbo._name])
  // the other framebuffer, another point: nothing ahead of them
  ctx.bindFramebuffer(FBT, other)
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, null, 0)), [['framebufferTexture2D', FBT, C0, ctx.TEXTURE_2D, 0, 0]])
  ctx.bindFramebuffer(FBT, fbo)
  assert.deepEqual(queued(() => ctx.framebufferRenderbuffer(FBT, GL.DEPTH_ATTACHMENT, ctx.RENDERBUFFER, null)), [['framebufferRenderbuffer', FBT, GL.DEPTH_ATTACHMENT, ctx.RENDERBUFFER, 0]])
  // the read framebuffer is its own binding
  ctx.bindFramebuffer(GL.READ_FRAMEBUFFER, other)
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(GL.READ_FRAMEBUFFER, C0, ctx.TEXTURE_2D, null, 0)).map(c => c[0]), ['framebufferTexture2D'])
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(GL.DRAW_FRAMEBUFFER, C0, ctx.TEXTURE_2D, null, 0)).map(c => c[0]), ['flush', 'framebufferTexture2D'])
  ctx.bindFramebuffer(FBT, fbo)
  // the page's own texture in its place: no flush, the record goes
  assert.deepEqual(queued(() => ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, own, 0)), [['framebufferTexture2D', FBT, C0, ctx.TEXTURE_2D, own._name, 0]])
  assert.equal(tex._attachments.length, 0)
  // attach, delete: the delete alone, and the record with it
  ctx.framebufferTexture2D(FBT, C0, ctx.TEXTURE_2D, tex, 0)
  const freed = fbo._name
  assert.deepEqual(queued(() => ctx.deleteFramebuffer(fbo)).filter(c => c[0] !== 'bindFramebuffer'), [['deleteFramebuffer', freed]])
  assert.equal(tex._attachments.length, 0)
  cleared.length = 0; ctx._clearOpaque(tex, 0)
  assert.deepEqual(cleared, [])
})
