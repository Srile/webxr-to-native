// hello-layers: WebXR Layers' quad, cylinder and equirect layers as compositor layers (host.json xr.layers), in one
// launch: two immersive sessions, each a few steps a few seconds long. The page checks what a page can see (the log's
// PASS / FAIL lines, then "hello-layers: PASS n/n" and READY, or FAILED); what the compositor shows is for the eye,
// or `node tools/device.mjs shot` (compositor layers are not in the eye buffer the bridge's `shot` returns).
//
// Session 1 (immersive-vr; `?first=ar` for immersive-ar), back to front:
//   EQ     equirect, static, uploaded once, made BEFORE the projection layer and shown alone for the first frames:
//          sky above, ground below, a white F on red straight ahead, green to the right, blue to the left
//   UNDER  quad UNDER the projection layer, drawn through a framebuffer every frame (a bar moves across it). The
//          projection layer draws a dark red wall there with a hole of alpha 0 (three.js's pattern) and a yellow chip
//          over the layer's top right corner: the picture shows through the hole, the chip is in front of it
//   the projection layer: cleared to alpha 0 (EQ is the sky), the wall, markers, and the reference panel PR
//   UP FB SR  three head-locked quads beside PR, the same picture in each: uploaded (RGBA8), drawn through a
//          framebuffer (RGBA8), drawn in linear light into SRGB8_ALPHA8. All four must look the same: colours
//          (grey ramp, primaries, mid tones) and the F upright, not mirrored. Bottom stripe: PR white, UP red, FB
//          green, SR blue
//   CYL    cylinder below, uploaded twice a second (its bar steps); yellow chips of the projection layer sit just
//          past its two ends
//   TMP    a static quad at the lower right, destroyed mid-session
// Steps: steady -> CYL's pose and TMP's width are NaN (the two must go, everything else stay; the host log names TMP's
// layer once) -> restored -> TMP destroyed -> session ended.
// Session 2 (immersive-ar where there is passthrough, else immersive-vr; `?second=vr`): a quad under the projection
// layer's hole again (passthrough around the wall), and three stereo quads (left-right, top-bottom, texture array):
// each must be red with an F in the left eye and blue in the right, never half and half.
// `hello.hold = true` (bridge eval) stops the steps; `hello.step()` takes the next one.
const log = (m) => console.log('hello-layers: ' + m)
const results = []
const check = (name, ok, detail = '') => { results.push(!!ok); log(`${ok ? 'PASS' : 'FAIL'} ${name}${detail ? ' (' + detail + ')' : ''}`) }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const query = new URLSearchParams(location.search)
const dwell = +(query.get('dwell') || 5000)
const thrown = (f) => { try { f(); return 'nothing' } catch (e) { return e.name } }

// ---- pictures: lists of [x0, y0, x1, y1, [r, g, b, a]] in the unit square, y up, colours as sRGB bytes ----
const F = (x0, y0, x1, y1, c) => { const w = x1 - x0, h = y1 - y0; return [[x0, y0, x0 + w * 0.28, y1, c], [x0, y1 - h * 0.2, x1, y1, c], [x0, y0 + h * 0.42, x0 + w * 0.72, y0 + h * 0.6, c]] }
const CHIPS = [[0, 0, 0], [64, 64, 64], [128, 128, 128], [188, 188, 188], [255, 255, 255], [255, 0, 0], [0, 255, 0], [0, 0, 255], [200, 100, 50], [50, 100, 200], [100, 200, 50], [255, 255, 0]]
function swatch(tag) {
  const r = [[0, 0, 1, 1, [96, 96, 96, 255]], [0, 0, 1, 0.07, [...tag, 255]], ...F(0.05, 0.14, 0.3, 0.92, [255, 255, 255, 255])]
  CHIPS.forEach((c, i) => { const col = i % 4, row = (i / 4) | 0; r.push([0.36 + col * 0.155, 0.14 + row * 0.265, 0.36 + col * 0.155 + 0.14, 0.14 + row * 0.265 + 0.25, [...c, 255]]) })
  return r
}
const barred = (bg, t) => [[0, 0, 1, 1, [...bg, 255]], ...F(0.04, 0.15, 0.2, 0.85, [255, 255, 255, 255]), [0.3 + 0.6 * t, 0.1, 0.34 + 0.6 * t, 0.9, [255, 255, 0, 255]], [0.25, 0.45, 0.98, 0.55, [0, 0, 0, 255]]]
const eyePicture = (c) => [[0, 0, 1, 1, [...c, 255]], ...F(0.3, 0.15, 0.7, 0.85, [255, 255, 255, 255])]
function rasterise(rects, w, h, out = new Uint8Array(w * h * 4), x = 0, y = 0, fullW = w) {
  for (const [x0, y0, x1, y1, c] of rects) {
    const ax = Math.round(x0 * w), bx = Math.round(x1 * w), ay = Math.round(y0 * h), by = Math.round(y1 * h)
    for (let j = ay; j < by; j++) for (let i = ax, o = ((y + j) * fullW + x + i) * 4; i < bx; i++, o += 4) { out[o] = c[0]; out[o + 1] = c[1]; out[o + 2] = c[2]; out[o + 3] = c[3] }
  }
  return out
}
// The equirect picture: u = 0.5 is straight ahead (-z), u grows to the right, v = 1 is up.
function panorama(w, h) {
  const out = new Uint8Array(w * h * 4)
  for (let j = 0; j < h; j++) for (let i = 0; i < w; i++) {
    const u = i / w, v = j / h, o = (j * w + i) * 4
    const stripe = Math.floor(u * 24) % 2, line = (i % (w / 24) < 2) || (j % (h / 12) < 2)
    let c = v > 0.5 ? [60 + 60 * stripe, 110 + 50 * stripe, 170 + 60 * (v - 0.5) * 2] : [90 + 40 * stripe, 70 + 30 * stripe, 40]
    if (line) c = [20, 20, 20]
    if (Math.abs(v - 0.5) < 0.12) { if (Math.abs(u - 0.5) < 0.05) c = [200, 0, 0]; else if (Math.abs(u - 0.75) < 0.03) c = [0, 200, 0]; else if (Math.abs(u - 0.25) < 0.03) c = [0, 0, 220] }
    out[o] = c[0]; out[o + 1] = c[1]; out[o + 2] = c[2]; out[o + 3] = 255
  }
  rasterise(F(0.47, 0.42, 0.53, 0.58, [255, 255, 255, 255]), w, h, out)
  return out
}

// ---- GL: flat rectangles ----
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true, alpha: true, antialias: false })
const prog = gl.createProgram()
for (const [type, src] of [[gl.VERTEX_SHADER, `#version 300 es
in vec2 p; uniform mat4 m; uniform vec4 r; void main() { gl_Position = m * vec4(mix(r.xy, r.zw, p), 0.0, 1.0); }`], [gl.FRAGMENT_SHADER, `#version 300 es
precision highp float; uniform vec4 c; uniform float lin; out vec4 o;
vec3 toLinear(vec3 s) { return mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s)); }
void main() { o = vec4(lin > 0.5 ? toLinear(c.rgb) : c.rgb, c.a); }`]]) { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(prog, s) }
gl.bindAttribLocation(prog, 0, 'p'); gl.linkProgram(prog)
const uM = gl.getUniformLocation(prog, 'm'), uR = gl.getUniformLocation(prog, 'r'), uC = gl.getUniformLocation(prog, 'c'), uLin = gl.getUniformLocation(prog, 'lin')
const vao = gl.createVertexArray(); gl.bindVertexArray(vao)
gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([0, 0, 1, 0, 0, 1, 1, 1]), gl.STATIC_DRAW)
gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0)
gl.disable(gl.DEPTH_TEST); gl.disable(gl.BLEND); gl.disable(gl.CULL_FACE)
const mul = (a, b) => { const o = new Float32Array(16); for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3]; return o }
// the unit square as a w x h panel centred at (x, y, z)
const panel = (x, y, z, w, h) => new Float32Array([w, 0, 0, 0, 0, h, 0, 0, 0, 0, 1, 0, x - w / 2, y - h / 2, z, 1])
const UNIT_TO_CLIP = new Float32Array([2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, -1, -1, 0, 1])
function drawRects(rects, m, linear = false) {
  gl.useProgram(prog); gl.bindVertexArray(vao); gl.uniformMatrix4fv(uM, false, m); gl.uniform1f(uLin, linear ? 1 : 0)
  for (const [x0, y0, x1, y1, c] of rects) { gl.uniform4f(uR, x0, y0, x1, y1); gl.uniform4f(uC, c[0] / 255, c[1] / 255, c[2] / 255, c[3] / 255); gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4) }
}
const layerFb = gl.createFramebuffer()
// Draws `rects` over the whole of a layer's sub-image (a view's region of the layer's texture).
function drawInto(sub, rects, linear = false) {
  gl.bindFramebuffer(gl.FRAMEBUFFER, layerFb)
  if (sub.imageIndex !== undefined && sub.colorTexture.__array) gl.framebufferTextureLayer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, sub.colorTexture, 0, sub.imageIndex)
  else gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, sub.colorTexture, 0)
  const v = sub.viewport; gl.viewport(v.x, v.y, v.width, v.height)
  drawRects(rects, UNIT_TO_CLIP, linear)
}
function readPixel(texture, x, y) {
  gl.bindFramebuffer(gl.FRAMEBUFFER, layerFb); gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0)
  const px = new Uint8Array(4); gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px); return Array.from(px)
}
function upload(sub, pixels) {
  gl.bindTexture(gl.TEXTURE_2D, sub.colorTexture); gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1)
  gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, sub.colorTextureWidth, sub.colorTextureHeight, gl.RGBA, gl.UNSIGNED_BYTE, pixels)
}

// ---- a session: its frame loop, the work queued for the next frame, the steps ----
const hello = globalThis.hello = { hold: false, phase: 'boot', frames: 0, step: null, session: null }
let stepWaiter = null
hello.step = () => { const w = stepWaiter; stepWaiter = null; if (w) w() }
// The next step: after `dwell` ms, or at hello.step() while hello.hold.
async function next(phase) {
  log(`PHASE ${hello.phase} (frame ${hello.frames})`)
  const until = performance.now() + dwell
  await new Promise((resolve) => { stepWaiter = resolve; const poll = () => { if (stepWaiter !== resolve) return; if (!hello.hold && performance.now() >= until) hello.step(); else setTimeout(poll, 100) }; poll() })
  hello.phase = phase
}
const pending = []
const inFrame = (f) => new Promise((resolve, reject) => pending.push((frame) => { try { resolve(f(frame)) } catch (e) { reject(e) } }))
const withTimeout = (p, ms, what) => { let t; return Promise.race([p, new Promise((_, r) => { t = setTimeout(() => r(new Error(what + ' timed out')), ms) })]).finally(() => clearTimeout(t)) }
// a point of the start pose's frame in the reference space; the layers there face the start pose
const at = (start, x, y, z) => { const m = start.matrix; return new XRRigidTransform({ x: m[0] * x + m[4] * y + m[8] * z + m[12], y: m[1] * x + m[5] * y + m[9] * z + m[13], z: m[2] * x + m[6] * y + m[10] * z + m[14] }, start.orientation) }

async function open(mode) {
  const session = await navigator.xr.requestSession(mode, { optionalFeatures: ['layers', 'local-floor'] })
  hello.session = session
  const local = await session.requestReferenceSpace('local'), viewer = await session.requestReferenceSpace('viewer')
  const binding = new XRWebGLBinding(session, gl)
  const s = { session, mode, local, viewer, binding, proj: null, draw: null, perFrame: [], ended: false }
  session.addEventListener('end', () => { s.ended = true })
  const fb = gl.createFramebuffer()
  session.requestAnimationFrame(function tick(t, frame) {
    if (s.ended) return
    session.requestAnimationFrame(tick)
    hello.frames++
    const pose = frame.getViewerPose(local)
    for (const p of pending.splice(0)) p(frame)
    for (const f of s.perFrame) f(frame, t)
    if (!s.proj || !pose) return
    for (const view of pose.views) {
      const sub = binding.getViewSubImage(s.proj, view)
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb)
      gl.framebufferTextureLayer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, sub.colorTexture, 0, sub.imageIndex)
      const v = sub.viewport; gl.viewport(v.x, v.y, v.width, v.height)
      gl.clearColor(0, 0, 0, 0); gl.clear(gl.COLOR_BUFFER_BIT)
      const viewProj = mul(view.projectionMatrix, view.transform.inverse.matrix)
      if (s.draw) s.draw(viewProj, mul(viewProj, pose.transform.matrix))
    }
  })
  return s
}
const WALL = [120, 20, 20, 255], YELLOW = [255, 255, 0, 255], HOLE = [0, 0, 0, 0]

async function first(mode) {
  const s = await open(mode)
  const { session, binding, local, viewer } = s
  check('the layers feature is granted and the binding makes all three kinds', session.enabledFeatures.includes('layers') && ['createQuadLayer', 'createCylinderLayer', 'createEquirectLayer'].every((m) => typeof binding[m] === 'function') && typeof XREquirectLayer === 'function')
  const caps = globalThis.__native?.xr?.caps?.() ?? {}
  log(`${mode}; the runtime composites: quad ${!!caps.quadLayers}, cylinder ${!!caps.cylinderLayers}, equirect ${!!caps.equirectLayers}`)

  // EQ: before the projection layer, alone in the list. XR frames must come for it.
  let eq = null
  if (caps.equirectLayers) {
    eq = binding.createEquirectLayer({ space: local, viewPixelWidth: 2048, viewPixelHeight: 1024, isStatic: true })
    session.updateRenderState({ layers: [eq] })
    const t0 = performance.now()
    let got = false
    try { got = await withTimeout(inFrame((frame) => { upload(binding.getSubImage(eq, frame), panorama(2048, 1024)); return true }), 8000, 'a frame without a projection layer') } catch (e) { log(String(e)) }
    check('XR frames come for a layer made before any projection layer', got, `${Math.round(performance.now() - t0)} ms`)
    check('a static layer needs no redraw once drawn, and cannot be drawn again', got && (await inFrame((frame) => eq.needsRedraw === false && thrown(() => binding.getSubImage(eq, frame)) === 'InvalidStateError')))
    hello.phase = 'equirect alone'; await next('setup')
  } else check('createEquirectLayer says NotSupportedError where the runtime has no equirect layers', thrown(() => binding.createEquirectLayer({ space: local, viewPixelWidth: 64, viewPixelHeight: 32 })) === 'NotSupportedError')

  s.proj = binding.createProjectionLayer({ textureType: 'texture-array', depthFormat: 0 })
  session.updateRenderState({ layers: eq ? [eq, s.proj] : [s.proj] })
  const start = await inFrame((frame) => { const p = frame.getViewerPose(local); if (!p) throw new Error('no viewer pose'); return new XRRigidTransform(p.transform.position, p.transform.orientation) })

  const under = binding.createQuadLayer({ space: local, viewPixelWidth: 768, viewPixelHeight: 512, width: 0.3, height: 0.2, transform: at(start, -0.45, -0.32, -1.5) })
  const row = [-0.63, -0.21, 0.21, 0.63], rowY = 0.27, rowZ = -1.5, half = 0.18
  const head = (i, init = {}) => binding.createQuadLayer({ space: viewer, viewPixelWidth: 512, viewPixelHeight: 512, width: half, height: half, transform: new XRRigidTransform({ x: row[i], y: rowY, z: rowZ }), ...init })
  const up = head(1), fbq = head(2), sr = head(3, { colorFormat: gl.SRGB8_ALPHA8 })
  const cyl = caps.cylinderLayers ? binding.createCylinderLayer({ space: local, viewPixelWidth: 1024, viewPixelHeight: 256, radius: 1.5, centralAngle: Math.PI / 3, aspectRatio: 4, transform: at(start, 0, -0.78, 0) }) : null
  const tmp = binding.createQuadLayer({ space: local, viewPixelWidth: 256, viewPixelHeight: 256, width: 0.15, height: 0.15, isStatic: true, transform: at(start, 0.5, -0.32, -1.5) })
  check('layers default to blending by their alpha', under.blendTextureSourceAlpha === true && up.blendTextureSourceAlpha === true)
  check('a colour format that is not offered is NotSupportedError', thrown(() => binding.createQuadLayer({ space: local, viewPixelWidth: 64, viewPixelHeight: 64, colorFormat: gl.RGBA16F })) === 'NotSupportedError')
  check('a layer larger than any image is refused', thrown(() => binding.createQuadLayer({ space: local, viewPixelWidth: 100000, viewPixelHeight: 64 })) !== 'nothing')
  session.updateRenderState({ layers: [...(eq ? [eq] : []), under, s.proj, up, fbq, sr, ...(cyl ? [cyl] : []), tmp] })

  // drawn once: uploaded, through a framebuffer, in linear light into sRGB; and TMP
  const drawnOnce = await inFrame((frame) => {
    const a = binding.getSubImage(up, frame)
    const cleared = readPixel(a.colorTexture, 100, 100)
    upload(a, rasterise(swatch([255, 0, 0]), 512, 512))
    drawInto(binding.getSubImage(fbq, frame), swatch([0, 255, 0]))
    drawInto(binding.getSubImage(sr, frame), swatch([0, 0, 255]), true)
    upload(binding.getSubImage(tmp, frame), rasterise(barred([40, 90, 40], 0.5), 256, 256))
    gl.deleteTexture(a.colorTexture)   // not the page's to delete: ignored
    return { cleared, texture: a.colorTexture, alive: gl.isTexture(a.colorTexture) }
  })
  check("a layer's texture is transparent black at the frame's first access", drawnOnce.cleared.every((v) => v === 0), drawnOnce.cleared.join(','))
  check("deleteTexture leaves a layer's texture alone", drawnOnce.alive)
  // UNDER every frame through a framebuffer; CYL twice a second by upload
  let underTexture = null, sameTexture = true, cylStep = 0, cylAt = -1e9
  s.perFrame.push((frame, t) => {
    const sub = binding.getSubImage(under, frame)
    if (underTexture === null) underTexture = sub.colorTexture; else if (sub.colorTexture !== underTexture) sameTexture = false
    drawInto(sub, barred([30, 60, 120], (t / 4000) % 1))
    if (cyl && !cyl.__gone && t - cylAt > 500) { cylAt = t; upload(binding.getSubImage(cyl, frame), rasterise(barred([90, 40, 110], (cylStep++ % 8) / 8), 1024, 256)) }
  })
  // the projection layer: the wall with its hole and chip, CYL's end markers, a magenta dot straight ahead, PR
  const startM = start.matrix
  const reference = swatch([255, 255, 255])
  s.draw = (viewProj, headProj) => {
    const world = mul(viewProj, startM)
    drawRects([[0, 0, 1, 1, WALL]], mul(world, panel(-0.45, -0.32, -1.5, 0.9, 0.6)))
    drawRects([[0, 0, 1, 1, HOLE]], mul(world, panel(-0.45, -0.32, -1.5, 0.6, 0.4)))
    drawRects([[0, 0, 1, 1, YELLOW]], mul(world, panel(-0.45 + 0.27, -0.32 + 0.17, -1.5, 0.1, 0.1)))
    for (const sgn of [-1, 1]) { const a = sgn * (Math.PI / 6 + 0.035); drawRects([[0, 0, 1, 1, YELLOW]], mul(world, panel(1.5 * Math.sin(a), -0.78, -1.5 * Math.cos(a), 0.06, 0.06))) }
    drawRects([[0, 0, 1, 1, [255, 0, 255, 255]]], mul(world, panel(0, 0, -3, 0.08, 0.08)))
    drawRects(reference, mul(headProj, panel(row[0], rowY, rowZ, half * 2, half * 2)))
  }
  hello.phase = 'steady'; await next('nan')
  check('the texture uploaded once still holds the picture', (await inFrame(() => readPixel(drawnOnce.texture, 256, 10))).join(',') === '255,0,0,255')
  check("a layer's texture is the same object every frame", sameTexture)

  // a pose that is not a number: that layer goes, nothing else does, frames keep coming
  const good = cyl ? cyl.transform : under.transform, victim = cyl || tmp, f0 = hello.frames
  victim.transform = new XRRigidTransform({ x: NaN, y: 0, z: 0 }); victim.__gone = true
  if (cyl) tmp.width = NaN   // the pose is caught by the runtime in JS, a size by native
  await next('restored')
  check('frames keep coming while a layer has a NaN pose and another a NaN size', hello.frames - f0 > 10, `${hello.frames - f0} frames`)
  victim.transform = cyl ? good : at(start, 0.5, -0.32, -1.5); victim.__gone = false
  tmp.width = 0.15
  await next('destroyed')
  tmp.destroy()
  check('a destroyed layer cannot be drawn', (await inFrame((frame) => thrown(() => binding.getSubImage(tmp, frame)))) === 'InvalidStateError')
  await next('ended')
  s.perFrame.length = 0; s.draw = null
  await session.end()
  check('the session ending ends its layers and its binding', thrown(() => binding.createQuadLayer({ space: local, viewPixelWidth: 64, viewPixelHeight: 64 })) === 'InvalidStateError' && !gl.isTexture(underTexture))
}

async function second(mode) {
  await sleep(1000)
  const s = await open(mode)
  const { session, binding, local, viewer } = s
  s.proj = binding.createProjectionLayer({ textureType: 'texture-array', depthFormat: 0 })
  session.updateRenderState({ layers: [s.proj] })
  const start = await inFrame((frame) => { const p = frame.getViewerPose(local); if (!p) throw new Error('no viewer pose'); return new XRRigidTransform(p.transform.position, p.transform.orientation) })
  const under = binding.createQuadLayer({ space: local, viewPixelWidth: 768, viewPixelHeight: 512, width: 0.3, height: 0.2, transform: at(start, 0, -0.32, -1.5) })
  const stereo = (i, init) => binding.createQuadLayer({ space: viewer, viewPixelWidth: 256, viewPixelHeight: 256, width: 0.18, height: 0.18, transform: new XRRigidTransform({ x: -0.42 + 0.42 * i, y: 0.27, z: -1.5 }), ...init })
  const lr = stereo(0, { layout: 'stereo-left-right' }), tb = stereo(1, { layout: 'stereo-top-bottom' })
  let arr = null
  try { arr = stereo(2, { layout: 'stereo', textureType: 'texture-array' }) } catch (e) { log('a stereo texture-array layer: ' + e.name + ': ' + e.message) }
  session.updateRenderState({ layers: [under, s.proj, lr, tb, ...(arr ? [arr] : [])] })
  const RED = [200, 30, 30], BLUE = [30, 30, 200]
  const sizes = await inFrame((frame) => {
    const out = []
    for (const layer of [lr, tb, arr]) {
      if (!layer) continue
      const l = binding.getSubImage(layer, frame, 'left'), r = binding.getSubImage(layer, frame, 'right')
      if (layer === arr) l.colorTexture.__array = true
      drawInto(l, eyePicture(RED)); drawInto(r, eyePicture(BLUE))
      out.push(`${l.colorTextureWidth}x${l.colorTextureHeight} L ${l.viewport.x},${l.viewport.y}/${l.imageIndex} R ${r.viewport.x},${r.viewport.y}/${r.imageIndex}`)
    }
    return out
  })
  check('stereo layers give each eye its region of one texture', sizes[0] === '512x256 L 0,0/0 R 256,0/0' && sizes[1] === '256x512 L 0,256/0 R 0,0/0' && (!arr || sizes[2] === '256x256 L 0,0/0 R 0,0/1'), sizes.join('; '))
  s.perFrame.push((frame, t) => drawInto(binding.getSubImage(under, frame), barred([30, 60, 120], (t / 4000) % 1)))
  const startM = start.matrix
  s.draw = (viewProj) => {
    const world = mul(viewProj, startM)
    drawRects([[0, 0, 1, 1, WALL]], mul(world, panel(0, -0.32, -1.5, 0.9, 0.6)))
    drawRects([[0, 0, 1, 1, HOLE]], mul(world, panel(0, -0.32, -1.5, 0.6, 0.4)))
    drawRects([[0, 0, 1, 1, YELLOW]], mul(world, panel(0.27, -0.32 + 0.17, -1.5, 0.1, 0.1)))
  }
  hello.phase = `second session (${mode})`; await next('done')
  check('a second session has layers of its own', hello.frames > 0 && !s.ended)
}

try {
  const ar = await navigator.xr.isSessionSupported('immersive-ar')
  await first(query.get('first') === 'ar' && ar ? 'immersive-ar' : 'immersive-vr')
  await second(query.get('second') !== 'vr' && ar ? 'immersive-ar' : 'immersive-vr')
} catch (e) { check('run', false, `${e?.name}: ${e?.message ?? e}\n${e?.stack ?? ''}`) }
const ok = results.length > 0 && results.every(Boolean)
log(`${ok ? 'PASS' : 'FAIL'} ${results.filter(Boolean).length}/${results.length}`)
log(ok ? 'READY' : 'FAILED')
