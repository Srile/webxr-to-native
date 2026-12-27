// layers.js — WebXR Layers' quad, cylinder and equirect layers over native compositor layers (host.json xr.layers).
//
// The layers themselves are IWER's (iwer/lib/host/content-layers.js: XRQuadLayer, XRCylinderLayer, the binding's
// createQuadLayer / createCylinderLayer / getSubImage, the layouts, isStatic and needsRedraw, the layer's pose in the
// base space every frame). This file is the host side of that contract, over `__native.xr.layerCreate / layerClear /
// layerDestroy / setLayers` (host/xr/openxr_device.cpp createAuxLayer):
//   beginSwapchain({ layer })    a native layer: a swapchain, and ONE texture the page draws for the layer's life
//   getLayerColorTexture(id)     that texture; cleared on the frame's first access (clearOnAccess)
//   submitLayers(list)           the frame's list as one Float32Array record per layer, sent when it changed or
//                                a layer was drawn
//   releaseSwapchain(id)         layer.destroy()
// and XREquirectLayer / createEquirectLayer, which IWER lacks, built on the same machinery.
//
// Why a page wants them: the runtime composites such a layer on every display refresh from the last frame the app
// submitted, at the head's newest pose, whatever the app's own frame rate, and samples it once, at the display's
// resolution (sharper text than a quad drawn into the eye buffer).
//
// What native does with the page's texture is in openxr_device.h: a frame in which the page drew it copies it into
// the layer's swapchain at the submit. So nothing here waits on the GL thread after the layer is made, and steady
// frames allocate nothing.
import { XRContentLayer, P_CONTENT_LAYER, P_SESSION, P_WEBGL_BINDING } from 'iwer/lib/host.js'

export const KIND_EQUIRECT = 1, KIND_QUAD = 2, KIND_CYLINDER = 3
export const LAYER_STRIDE = 16, LAYER_MAX = 8                      // host/xr/openxr_device.h kAuxStride, kAuxMax
export const FLAG_BLEND = 1, FLAG_REDRAWN = 4, FLAG_UNLISTED = 8   // kAuxBlend, kAuxRedrawn, kAuxUnlisted
const LAYOUT = { mono: 0, 'stereo-left-right': 1, 'stereo-top-bottom': 2, stereo: 3 }
const KIND = { equirect: KIND_EQUIRECT, quad: KIND_QUAD, cylinder: KIND_CYLINDER }
const GL_RGBA8 = 0x8058, GL_SRGB8_ALPHA8 = 0x8C43
const TWO_PI = Math.PI * 2, HALF_PI = Math.PI / 2
// XRLayerInit.colorFormat → the format of the texture the page draws. The layer has alpha either way.
function textureFormat(f) {
  switch (f) {
    case 0x1908: case 0x1907: case 0x8058: case 0x8051: return GL_RGBA8          // RGBA, RGB, RGBA8, RGB8
    case 0x8C42: case 0x8C40: case 0x8C43: case 0x8C41: return GL_SRGB8_ALPHA8   // SRGB_ALPHA_EXT, SRGB_EXT, SRGB8_ALPHA8, SRGB8
  }
  return 0
}
const numberOr = (v, d) => (v === undefined ? d : Number(v))

// WebXR Layers' XREquirectLayer: the inside of a sphere (or a part of one) around `transform`. An IWER content
// layer like the other two; `radius` 0 is infinitely far.
export class XREquirectLayer extends XRContentLayer {
  get radius() { return this[P_CONTENT_LAYER].radius }
  set radius(v) { this[P_CONTENT_LAYER].radius = Number(v) }
  get centralHorizontalAngle() { return this[P_CONTENT_LAYER].centralAngle }
  set centralHorizontalAngle(v) { this[P_CONTENT_LAYER].centralAngle = Number(v) }
  get upperVerticalAngle() { return this[P_CONTENT_LAYER].upperVerticalAngle }
  set upperVerticalAngle(v) { this[P_CONTENT_LAYER].upperVerticalAngle = Number(v) }
  get lowerVerticalAngle() { return this[P_CONTENT_LAYER].lowerVerticalAngle }
  set lowerVerticalAngle(v) { this[P_CONTENT_LAYER].lowerVerticalAngle = Number(v) }
}

// `host` is index.js's side:
//   nx                  __native.xr
//   caps()              __native.xr.caps(): quadLayers, cylinderLayers, equirectLayers
//   wrapTexture(name)   GL texture name -> WebGLTexture
//   releaseTexture(tex) the wrapper of a layer's texture that is going away
//   frameId()           the running host frame's serial
//   firstLayer()        a layer exists: XR frames drive the page from here on
//   log(level, text)
// Returns { hooks, init, created, createEquirect, frameDone, end }.
export function installLayers(g, host) {
  const DOMException = g.DOMException || globalThis.DOMException
  const nx = host.nx
  const records = new Map()   // native layer id -> { id, kind, texture, clear, clearedFrame, state }

  // ---- IWER's hooks (XRHostBackend) ------------------------------------------------------------------------
  // beginSwapchain for a layer. A refusal the page can act on is thrown (it passes through IWER's create); null is
  // IWER's OperationError.
  function create(o) {
    const kind = KIND[o.layer] | 0, c = host.caps()
    if (!(kind === KIND_QUAD ? c.quadLayers : kind === KIND_CYLINDER ? c.cylinderLayers : kind === KIND_EQUIRECT && c.equirectLayers))
      throw new DOMException("This system's runtime does not composite " + o.layer + ' layers.', 'NotSupportedError')
    const format = textureFormat(o.format >>> 0)
    if (!format) throw new DOMException('colorFormat 0x' + (o.format >>> 0).toString(16) + ' is not supported for a ' + o.layer + ' layer (RGBA8 or SRGB8_ALPHA8).', 'NotSupportedError')
    let res = null
    try { res = nx.layerCreate(kind, o.width | 0, o.height | 0, !!o.isStatic, o.arraySize === 2 ? 2 : 1, format, o.textureType === 'texture-array') } catch (e) { host.log(3, 'xr.layerCreate failed: ' + e) }
    if (!res || !(res.id > 0)) return null
    const texture = host.wrapTexture(res.texture)
    // the page may not delete it (webgl/context.js deleteTexture), as a browser's opaque texture
    if (texture && typeof texture === 'object') { try { texture._ifmt = format; texture._hostOwned = true } catch (e) {} }
    records.set(res.id, { id: res.id, kind, texture, clear: true, clearedFrame: -1, state: null })
    host.firstLayer()
    return { id: res.id, width: o.width, height: o.height, arraySize: o.arraySize }
  }
  function getLayerColorTexture(id) {
    const rec = records.get(id)
    if (rec === undefined) return null
    if (rec.clear) {
      const now = host.frameId()
      if (rec.clearedFrame !== now) { rec.clearedFrame = now; try { nx.layerClear(id) } catch (e) { host.log(3, 'xr.layerClear failed: ' + e) } }
    }
    return rec.texture
  }
  function releaseSwapchain(id) {
    const rec = records.get(id)
    if (rec === undefined) return
    records.delete(id)
    try { host.releaseTexture(rec.texture) } catch (e) {}
    try { nx.layerDestroy(id) } catch (e) { host.log(2, 'xr.layerDestroy failed: ' + e) }
  }
  // The frame's list to native: one record of LAYER_STRIDE floats per layer, back to front (openxr_device.h).
  const order = new Float32Array((LAYER_MAX + 1) * LAYER_STRIDE), sent = new Float32Array(order.length)
  let sentCount = 0
  function send(count) {
    sent.set(order); sentCount = count
    try { nx.setLayers(order, count) } catch (e) { host.log(3, 'xr.setLayers failed: ' + e) }
  }
  function submitLayers(list) {
    let count = 0, extra = 0, drawn = false
    for (let i = 0; i < list.length && count <= LAYER_MAX; i++) {
      const e = list[i], at = count * LAYER_STRIDE
      if (e.kind === 'projection') { order.fill(0, at, at + LAYER_STRIDE); count++; continue }
      if (extra >= LAYER_MAX) continue
      const rec = records.get(e.id)
      if (rec === undefined) continue
      // A layer the page drew whose space has no pose this frame, or that is not in its list: the picture goes into
      // the swapchain, the layer is not shown.
      const shown = e.listed && e.located
      if (!shown && !e.redrawn) continue
      if (e.redrawn) drawn = true
      order[at] = e.id
      order[at + 1] = e.viewerSpace ? 1 : 0
      order[at + 2] = (e.blendTextureSourceAlpha ? FLAG_BLEND : 0) | (e.redrawn ? FLAG_REDRAWN : 0) | (shown ? 0 : FLAG_UNLISTED)
      const p = e.pose
      order[at + 3] = p[0]; order[at + 4] = p[1]; order[at + 5] = p[2]; order[at + 6] = p[3]; order[at + 7] = p[4]; order[at + 8] = p[5]; order[at + 9] = p[6]
      if (rec.kind === KIND_QUAD) { order[at + 10] = e.width; order[at + 11] = e.height; order[at + 12] = 0; order[at + 13] = 0 }   // whole extents already
      else if (rec.kind === KIND_CYLINDER) { order[at + 10] = e.radius; order[at + 11] = e.centralAngle; order[at + 12] = e.aspectRatio; order[at + 13] = 0 }
      else { const s = rec.state; order[at + 10] = e.radius; order[at + 11] = e.centralAngle; order[at + 12] = s ? s.upperVerticalAngle : HALF_PI; order[at + 13] = s ? s.lowerVerticalAngle : -HALF_PI }
      order[at + 14] = LAYOUT[e.layout] | 0
      order[at + 15] = 0
      count++; extra++
    }
    if (extra === 0) count = 0   // the projection layer alone: native's default
    // Sent when it differs from the last one sent, and always when a layer was drawn (native copies its texture then).
    let same = !drawn && count === sentCount
    for (let i = 0, n = count * LAYER_STRIDE; same && i < n; i++) if (order[i] !== sent[i]) same = false
    if (!same) send(count)
  }
  const hooks = { getLayerColorTexture, releaseSwapchain, submitLayers }

  // ---- the binding's side ----------------------------------------------------------------------------------
  // The init IWER gets: its own clearOnAccess (a framebuffer, three state queries and a clear on the page's context
  // for every drawn layer, every frame) is off; the clear is native's, one queued command (getLayerColorTexture).
  const init = (i) => (i && typeof i === 'object' ? { ...i, clearOnAccess: false } : i)
  function created(layer, pageInit) {
    const state = layer[P_CONTENT_LAYER], rec = records.get(state.id)
    if (rec !== undefined) { rec.clear = !pageInit || pageInit.clearOnAccess !== false; rec.state = state }
    return layer
  }
  // XRWebGLBinding.createEquirectLayer. IWER's own create does the work with a kind it does not know: the kind only
  // names the swapchain's layer for the host and picks the class, which is put right here.
  function createEquirect(binding, pageInit) {
    const b = binding[P_WEBGL_BINDING], session = b.session, s = session[P_SESSION]
    if (s.ended) throw new DOMException('The XRSession of this XRWebGLBinding has already ended.', 'InvalidStateError')
    if (!s.host) throw new DOMException('Layers need a session driven by the host.', 'NotSupportedError')
    if (!s.enabledFeatures.includes('layers')) throw new DOMException("createEquirectLayer needs the 'layers' feature.", 'NotSupportedError')
    if (!host.caps().equirectLayers) throw new DOMException("This system's runtime does not composite equirect layers.", 'NotSupportedError')
    const layer = s.host.layers.create('equirect', b.context, init(pageInit))
    Object.setPrototypeOf(layer, XREquirectLayer.prototype)
    const state = layer[P_CONTENT_LAYER]
    state.radius = numberOr(pageInit.radius, 0)
    state.centralAngle = numberOr(pageInit.centralHorizontalAngle, TWO_PI)
    state.upperVerticalAngle = numberOr(pageInit.upperVerticalAngle, HALF_PI)
    state.lowerVerticalAngle = numberOr(pageInit.lowerVerticalAngle, -HALF_PI)
    return created(layer, pageInit)
  }

  // After each host frame. IWER hands over no list while the session presents through an XRWebGLLayer: a list
  // native still holds from before goes.
  function frameDone(session) { if (sentCount > 0 && session.renderState.baseLayer) { order.fill(0); send(0) } }
  // The session is over: its native layers went with it (__native.xr.end), IWER has marked the page's layer objects
  // destroyed. The textures' wrappers go, and a new session starts with native's default list.
  function end() {
    for (const rec of records.values()) {
      try { host.releaseTexture(rec.texture) } catch (e) {}
      try { nx.layerDestroy(rec.id) } catch (e) {}   // nothing left to destroy unless the host ended the session itself
    }
    records.clear()
    if (sentCount > 0) { order.fill(0); send(0) }
  }

  return { hooks, create, init, created, createEquirect, frameDone, end }
}
