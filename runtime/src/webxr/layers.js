// layers.js — WebXR Layers' compositor layers beside the projection layer: XREquirectLayer, XRQuadLayer and
// XRCylinderLayer, made by XRWebGLBinding.createEquirectLayer / createQuadLayer / createCylinderLayer and filled
// through XRWebGLBinding.getSubImage. IWER has projection layers only; these are the host's own, over
// `__native.xr.layerCreate / layerAcquire / layerDestroy / setLayers` (host/xr/openxr_device.cpp createAuxLayer:
// XR_KHR_composition_layer_equirect2, XrCompositionLayerQuad, XR_KHR_composition_layer_cylinder).
//
// Why a page wants them: the runtime composites such a layer on every display refresh from the last frame the app
// submitted, at the head's newest pose, whatever the app's own frame rate. A loading picture in an equirect layer
// stays steady while the page compiles shaders and delivers a frame a second.
//
// What is implemented (what a page that uploads a picture needs):
// - `layout: 'mono'` (or 'default'), `textureType: 'texture'`, one mip level, an RGBA colour format. The swapchain is
//   sRGB: the page's sRGB-encoded bytes are stored as they are and decoded by the compositor.
// - `isStatic`: one image, drawn once (`needsRedraw` is true until it has been). A layer that is not static gives a
//   new image at each getSubImage, to be drawn whole.
// - `space` (any XRSpace) and `transform`, re-read every frame: moving a layer costs no upload. A layer in the
//   viewer space (or an offset of it) is submitted head-locked.
// - `blendTextureSourceAlpha` (default false: the layer is opaque), premultiplied alpha as WebXR has it.
// - The page's order in `renderState.layers` is the compositor's, back to front, the projection layer included.
//   A list set during a frame (updateRenderState) is submitted with that frame already.
// - `destroy()`: the native swapchain goes two submitted frames after the layer left the list (never while the
//   compositor may still show it).
// Not implemented: stereo layouts, texture arrays, mip levels, depth, XRMediaBinding, cube layers, the `redraw` event.
import { XRCompositionLayer, XRProjectionLayer, XRWebGLSubImage, XRViewport, XRSpace, XRRigidTransform, P_SPACE, P_REF_SPACE, P_SESSION, P_WEBGL_BINDING } from 'iwer/lib/host.js'

export const KIND_EQUIRECT = 1, KIND_QUAD = 2, KIND_CYLINDER = 3
export const LAYER_STRIDE = 16, LAYER_MAX = 8   // host/xr/openxr_device.h kAuxStride, kAuxMax
const GL_SRGB8_ALPHA8 = 0x8C43
const P_HOST_LAYER = Symbol('@webxr-host/layer')

// 4x4 column-major helpers over the scratch below (no allocation per frame).
const mA = new Float32Array(16), mB = new Float32Array(16)
function mul(out, a, b) {
  for (let c = 0; c < 4; c++) {
    const b0 = b[c * 4], b1 = b[c * 4 + 1], b2 = b[c * 4 + 2], b3 = b[c * 4 + 3]
    out[c * 4] = a[0] * b0 + a[4] * b1 + a[8] * b2 + a[12] * b3
    out[c * 4 + 1] = a[1] * b0 + a[5] * b1 + a[9] * b2 + a[13] * b3
    out[c * 4 + 2] = a[2] * b0 + a[6] * b1 + a[10] * b2 + a[14] * b3
    out[c * 4 + 3] = a[3] * b0 + a[7] * b1 + a[11] * b2 + a[15] * b3
  }
}
// A rigid matrix's position and unit quaternion into out[at .. at + 6].
function writePose(out, at, m) {
  out[at] = m[12]; out[at + 1] = m[13]; out[at + 2] = m[14]
  const m00 = m[0], m11 = m[5], m22 = m[10], tr = m00 + m11 + m22
  let x, y, z, w
  if (tr > 0) { const s = Math.sqrt(tr + 1) * 2; w = s / 4; x = (m[6] - m[9]) / s; y = (m[8] - m[2]) / s; z = (m[1] - m[4]) / s }
  else if (m00 > m11 && m00 > m22) { const s = Math.sqrt(1 + m00 - m11 - m22) * 2; w = (m[6] - m[9]) / s; x = s / 4; y = (m[1] + m[4]) / s; z = (m[8] + m[2]) / s }
  else if (m11 > m22) { const s = Math.sqrt(1 + m11 - m00 - m22) * 2; w = (m[8] - m[2]) / s; x = (m[1] + m[4]) / s; y = s / 4; z = (m[6] + m[9]) / s }
  else { const s = Math.sqrt(1 + m22 - m00 - m11) * 2; w = (m[1] - m[4]) / s; x = (m[8] + m[2]) / s; y = (m[6] + m[9]) / s; z = s / 4 }
  const len = Math.hypot(x, y, z, w) || 1
  out[at + 3] = x / len; out[at + 4] = y / len; out[at + 5] = z / len; out[at + 6] = w / len
}
const isViewer = (space) => { const r = space[P_REF_SPACE]; return !!r && r.type === 'viewer' }
// The layer's pose into out[at .. at + 6]; returns 1 when it hangs off the viewer space (head-locked), else 0 (the
// host's base space, IWER's global space). `transform` is the layer's own, in `space`.
function layerPose(out, at, space, transform) {
  const chain = []
  let viewer = 0
  for (let s = space; s; s = s[P_SPACE].parentSpace) {
    const parent = s[P_SPACE].parentSpace
    if (isViewer(s) && !(parent && isViewer(parent))) { viewer = 1; break }  // the viewer space itself: the head
    chain.push(s[P_SPACE].offsetMatrix)
  }
  let cur = mA, next = mB
  cur.fill(0); cur[0] = cur[5] = cur[10] = cur[15] = 1
  for (let i = chain.length - 1; i >= 0; i--) { mul(next, cur, chain[i]); const t = cur; cur = next; next = t }
  if (transform) { mul(next, cur, transform.matrix); cur = next }
  writePose(out, at, cur)
  return viewer
}

const num = (v, d) => (typeof v === 'number' && Number.isFinite(v) ? v : d)

// Installs the layer classes and the binding's factories. `host` is index.js's side:
//   nx            __native.xr
//   wrapTexture   GL texture name -> WebGLTexture
//   releaseTexture(tex)  the wrapper of a swapchain image that is going away
//   frameId()     the running host frame's serial; inFrame() whether one is running
//   log(level, text)
// Returns { XREquirectLayer, XRQuadLayer, XRCylinderLayer, extend(BindingClass), sync(session), end() }.
export function installLayers(g, host) {
  const DOMException = g.DOMException || globalThis.DOMException
  const nx = host.nx
  const live = new Set()

  class XRHostCompositionLayer extends XRCompositionLayer {
    constructor(session, kind, init) {
      if (!init || !(init.space instanceof XRSpace)) throw new TypeError('The layer needs an XRSpace as its `space`.')
      const layout = init.layout === undefined ? 'mono' : init.layout
      if (layout !== 'mono' && layout !== 'default') throw new DOMException("Only layout 'mono' is supported for this layer.", 'NotSupportedError')
      if (init.textureType !== undefined && init.textureType !== 'texture') throw new DOMException("Only textureType 'texture' is supported for this layer.", 'NotSupportedError')
      const width = init.viewPixelWidth | 0, height = init.viewPixelHeight | 0
      if (!(width > 0) || !(height > 0)) throw new TypeError('viewPixelWidth and viewPixelHeight must be positive.')
      if (init.transform != null && !(init.transform instanceof XRRigidTransform)) throw new TypeError('transform must be an XRRigidTransform.')
      super({ session, layout: 'mono' })
      const isStatic = !!init.isStatic
      let id = 0
      try { id = nx.layerCreate(kind, width, height, isStatic) | 0 } catch (e) { host.log(3, 'xr.layerCreate failed: ' + e) }
      if (!id) throw new DOMException('The compositor layer could not be created.', 'OperationError')
      this[P_HOST_LAYER] = {
        id, kind, width, height, isStatic, session,
        space: init.space, transform: init.transform || new XRRigidTransform(),
        blend: !!init.blendTextureSourceAlpha, drawn: false, destroyed: false,
        acquiredFrame: -1, sub: null, textures: [],
        p0: 0, p1: 0, p2: 0, p3: 0,
      }
      live.add(this)
    }
    get space() { return this[P_HOST_LAYER].space }
    set space(v) { if (!(v instanceof XRSpace)) throw new TypeError('space must be an XRSpace.'); this[P_HOST_LAYER].space = v }
    get transform() { return this[P_HOST_LAYER].transform }
    set transform(v) { if (!(v instanceof XRRigidTransform)) throw new TypeError('transform must be an XRRigidTransform.'); this[P_HOST_LAYER].transform = v }
    get isStatic() { return this[P_HOST_LAYER].isStatic }
    get needsRedraw() { const s = this[P_HOST_LAYER]; return !s.destroyed && !s.drawn }
    get blendTextureSourceAlpha() { return this[P_HOST_LAYER].blend }
    set blendTextureSourceAlpha(v) { this[P_HOST_LAYER].blend = !!v }
    get mipLevels() { return 1 }
    destroy() {
      const s = this[P_HOST_LAYER]
      if (s.destroyed) return
      s.destroyed = true
      live.delete(this)
      for (let i = 0; i < s.textures.length; i++) { try { host.releaseTexture(s.textures[i]) } catch (e) {} }
      s.textures.length = 0
      if (s.sub) s.sub.colorTexture = null
      try { nx.layerDestroy(s.id) } catch (e) { host.log(2, 'xr.layerDestroy failed: ' + e) }
    }
  }

  class XREquirectLayer extends XRHostCompositionLayer {
    constructor(session, init) {
      super(session, KIND_EQUIRECT, init)
      const s = this[P_HOST_LAYER]
      s.p0 = num(init.radius, 0); s.p1 = num(init.centralHorizontalAngle, 6.283185307179586); s.p2 = num(init.upperVerticalAngle, 1.5707963267948966); s.p3 = num(init.lowerVerticalAngle, -1.5707963267948966)
    }
    get radius() { return this[P_HOST_LAYER].p0 } set radius(v) { this[P_HOST_LAYER].p0 = num(v, 0) }
    get centralHorizontalAngle() { return this[P_HOST_LAYER].p1 } set centralHorizontalAngle(v) { this[P_HOST_LAYER].p1 = num(v, 6.283185307179586) }
    get upperVerticalAngle() { return this[P_HOST_LAYER].p2 } set upperVerticalAngle(v) { this[P_HOST_LAYER].p2 = num(v, 1.5707963267948966) }
    get lowerVerticalAngle() { return this[P_HOST_LAYER].p3 } set lowerVerticalAngle(v) { this[P_HOST_LAYER].p3 = num(v, -1.5707963267948966) }
  }
  // WebXR's quad `width` and `height` are half extents (three.js passes its plane's size / 2): the quad spans
  // -width..+width. OpenXR's XrExtent2Df is the whole size; sync() doubles them.
  class XRQuadLayer extends XRHostCompositionLayer {
    constructor(session, init) {
      super(session, KIND_QUAD, init)
      const s = this[P_HOST_LAYER]
      s.p0 = num(init.width, 1); s.p1 = num(init.height, 1)
    }
    get width() { return this[P_HOST_LAYER].p0 } set width(v) { this[P_HOST_LAYER].p0 = num(v, 1) }
    get height() { return this[P_HOST_LAYER].p1 } set height(v) { this[P_HOST_LAYER].p1 = num(v, 1) }
  }
  class XRCylinderLayer extends XRHostCompositionLayer {
    constructor(session, init) {
      super(session, KIND_CYLINDER, init)
      const s = this[P_HOST_LAYER]
      s.p0 = num(init.radius, 2); s.p1 = num(init.centralAngle, 0.78539); s.p2 = num(init.aspectRatio, 2)
    }
    get radius() { return this[P_HOST_LAYER].p0 } set radius(v) { this[P_HOST_LAYER].p0 = num(v, 2) }
    get centralAngle() { return this[P_HOST_LAYER].p1 } set centralAngle(v) { this[P_HOST_LAYER].p1 = num(v, 0.78539) }
    get aspectRatio() { return this[P_HOST_LAYER].p2 } set aspectRatio(v) { this[P_HOST_LAYER].p2 = num(v, 2) }
  }
  for (const [C, name] of [[XREquirectLayer, 'XREquirectLayer'], [XRQuadLayer, 'XRQuadLayer'], [XRCylinderLayer, 'XRCylinderLayer']]) Object.defineProperty(C, 'name', { value: name })

  const sessionOf = (binding) => {
    const session = binding[P_WEBGL_BINDING].session
    if (session[P_SESSION].ended) throw new DOMException('The XRSession of this XRWebGLBinding has already ended.', 'InvalidStateError')
    if (!session[P_SESSION].host) throw new DOMException('Compositor layers need a session driven by the host.', 'NotSupportedError')
    return session
  }
  // The factories go on the binding's prototype only for the kinds the runtime composites, so a page's feature test
  // ('createEquirectLayer' in XRWebGLBinding.prototype) is true exactly when the layer will show.
  function extend(Binding, caps) {
    const proto = Binding.prototype
    const define = (name, value) => { if (!Object.prototype.hasOwnProperty.call(proto, name)) Object.defineProperty(proto, name, { value, writable: true, configurable: true, enumerable: false }) }
    if (!nx || typeof nx.layerCreate !== 'function' || typeof nx.setLayers !== 'function') return false
    if (caps.equirectLayers) define('createEquirectLayer', function createEquirectLayer(init) { return new XREquirectLayer(sessionOf(this), init) })
    if (caps.quadLayers) define('createQuadLayer', function createQuadLayer(init) { return new XRQuadLayer(sessionOf(this), init) })
    if (caps.cylinderLayers) define('createCylinderLayer', function createCylinderLayer(init) { return new XRCylinderLayer(sessionOf(this), init) })
    if (!(caps.equirectLayers || caps.quadLayers || caps.cylinderLayers)) return false
    define('getSubImage', function getSubImage(layer, frame) {
      if (!(layer instanceof XRHostCompositionLayer)) throw new TypeError('getSubImage expects an equirect, quad or cylinder layer.')
      if (!frame || typeof frame !== 'object') throw new TypeError('getSubImage expects an XRFrame.')
      const s = layer[P_HOST_LAYER]
      if (s.destroyed) throw new DOMException('The layer has been destroyed.', 'InvalidStateError')
      if (!host.inFrame()) throw new DOMException('getSubImage must be called within an XR frame.', 'InvalidStateError')
      if (s.sub === null) s.sub = new XRWebGLSubImage({ viewport: new XRViewport(0, 0, s.width, s.height), arrayLayer: 0, textureSize: { width: s.width, height: s.height } })
      const now = host.frameId()
      if (s.acquiredFrame !== now) {
        if (s.isStatic && s.drawn) throw new DOMException('A static layer is drawn once.', 'InvalidStateError')
        let name = 0
        try { name = nx.layerAcquire(s.id) >>> 0 } catch (e) { host.log(3, 'xr.layerAcquire failed: ' + e) }
        if (!name) throw new DOMException("The layer's image could not be acquired.", 'OperationError')
        const tex = host.wrapTexture(name)
        if (tex && typeof tex === 'object') { try { tex._ifmt = GL_SRGB8_ALPHA8 } catch (e) {} if (s.textures.indexOf(tex) < 0) s.textures.push(tex) }
        s.sub.colorTexture = tex
        s.acquiredFrame = now
        s.drawn = true
      }
      return s.sub
    })
    return true
  }

  // The frame's layer order to native, when it changed: one record of LAYER_STRIDE floats per layer, back to front.
  const order = new Float32Array((LAYER_MAX + 1) * LAYER_STRIDE), sent = new Float32Array(order.length)
  let sentCount = 0
  function sync(session) {
    if (!nx || typeof nx.setLayers !== 'function') return
    // The list the page has just set (it becomes the session's render state as the next frame starts) already
    // decides this frame's submit: a layer made and filled in this frame shows from this frame, not the next. Its
    // picture is in its swapchain by then (native lists a layer only once its first image has been released).
    const pending = session[P_SESSION].pendingRenderState
    const list = pending && pending.layers ? pending.layers : session.renderState.layers
    let count = 0, extra = 0, projection = false
    if (list && live.size > 0) {
      for (let i = 0; i < list.length && count <= LAYER_MAX; i++) {
        const layer = list[i], at = count * LAYER_STRIDE
        if (layer instanceof XRHostCompositionLayer) {
          const s = layer[P_HOST_LAYER]
          if (s.destroyed || extra >= LAYER_MAX) continue
          order[at] = s.id
          order[at + 1] = layerPose(order, at + 3, s.space, s.transform)
          order[at + 2] = s.blend ? 1 : 0
          order[at + 10] = s.kind === KIND_QUAD ? s.p0 * 2 : s.p0; order[at + 11] = s.kind === KIND_QUAD ? s.p1 * 2 : s.p1; order[at + 12] = s.p2; order[at + 13] = s.p3
          order[at + 14] = 0; order[at + 15] = 0
          count++; extra++
        } else if (layer instanceof XRProjectionLayer && !projection) {
          projection = true
          order.fill(0, at, at + LAYER_STRIDE)
          count++
        }
      }
    }
    if (extra === 0) count = 0   // the projection layer alone: native's default
    let same = count === sentCount
    for (let i = 0, n = count * LAYER_STRIDE; same && i < n; i++) if (order[i] !== sent[i]) same = false
    if (same) return
    sent.set(order); sentCount = count
    try { nx.setLayers(order, count) } catch (e) { host.log(3, 'xr.setLayers failed: ' + e) }
  }
  // The session is over: its native swapchains went with it. The page's layer objects are dead.
  function end() {
    for (const layer of live) {
      const s = layer[P_HOST_LAYER]
      s.destroyed = true
      for (let i = 0; i < s.textures.length; i++) { try { host.releaseTexture(s.textures[i]) } catch (e) {} }
      s.textures.length = 0
      if (s.sub) s.sub.colorTexture = null
    }
    live.clear()
    sentCount = 0
  }

  g.XREquirectLayer = XREquirectLayer
  g.XRQuadLayer = XRQuadLayer
  g.XRCylinderLayer = XRCylinderLayer
  return { XREquirectLayer, XRQuadLayer, XRCylinderLayer, extend, sync, end }
}
