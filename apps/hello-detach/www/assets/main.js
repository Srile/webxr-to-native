// hello-detach: a projection layer's colorTexture attached to the page's own framebuffer each frame, drawn into, and
// then taken off again in every way a page can: a null attach (in each attach form), framebufferRenderbuffer(null),
// a deleted texture, another texture in its place, and deleteFramebuffer (the framebuffer made anew next frame).
// Fixed foveation is on (host.json xr.foveation): pull request #23 reported Quest 3's Adreno driver crashing on such
// a detach at the runtime's next fence sync.
//
// A variant is "<form>:<op>,<op>" and runs for 90 frames:
//   form  2d | ms2d (WEBGL_multisampled_render_to_texture)           a 'texture' layer, both eyes side by side
//         layer | mv (OVR_multiview2) | mvms (OCULUS_multiview)       a 'texture-array' layer (a second session)
//   op    none | clear (the page clears, as three.js does) | flush | finish | detach (the form's own call, null) |
//         detach2d (framebufferTexture2D null) | rbdetach (framebufferRenderbuffer null) | deltex (a deleted
//         texture) | replace (the page's own texture) | rbreplace (its own renderbuffer) | unbind |
//         delete (deleteFramebuffer)
// On its last 8 frames a variant also checks what the page can see: the image arrives cleared (the runtime's
// frame-start clear, also after a detach), the draw lands (the page's depth buffer was cleared with it), a detached
// point reads back as empty, what the page put in the image's place is still there next frame, a deleted
// framebuffer is gone. The log has "begin <variant>" / "end <variant>: ok" per variant (a crash leaves the last
// "begin"), then "hello-detach: PASS n/n" (or FAIL) and READY / FAILED.
// localStorage 'hello-detach.plan' (space-separated variants) and 'hello-detach.frames' replace the defaults:
//   HOST_PORT=9247 node tools/bridge.mjs eval 'localStorage.setItem("hello-detach.plan", "2d:detach mv:delete")'
const log = (m) => console.log('hello-detach: ' + m)
const stored = (k) => { try { return localStorage.getItem('hello-detach.' + k) } catch { return null } }
const FRAMES = Math.max(10, +(stored('frames') || 90)), CHECKED = 8, SAMPLES = 4
const DEFAULT = ['2d:none', '2d:flush,detach', '2d:detach', '2d:rbdetach', '2d:deltex', '2d:replace', '2d:rbreplace', '2d:unbind', '2d:clear,detach',
  '2d:flush,delete', '2d:delete', '2d:detach,delete', 'ms2d:none', 'ms2d:detach', 'ms2d:detach2d', 'ms2d:delete', 'ms2d:detach,delete',
  'layer:none', 'layer:detach', 'layer:delete', 'mv:none', 'mv:detach', 'mv:rbdetach', 'mv:delete', 'mv:detach,delete',
  'mvms:none', 'mvms:detach', 'mvms:delete']
const ARRAY = { layer: true, mv: true, mvms: true }

const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
const msrtt = gl.getExtension('WEBGL_multisampled_render_to_texture')
const mvExt = gl.getExtension('OCULUS_multiview') || gl.getExtension('OVR_multiview2')
const FB = gl.FRAMEBUFFER, C0 = gl.COLOR_ATTACHMENT0
log(`renderer ${gl.getParameter(gl.RENDERER)}, ${gl.getParameter(gl.VERSION)}; msrtt ${!!msrtt}, multiview ${!!mvExt}${mvExt && mvExt.framebufferTextureMultisampleMultiviewOVR ? ' (multisampled too)' : ''}`)

function program(vs, fs) {
  const p = gl.createProgram()
  for (const [type, src] of [[gl.VERTEX_SHADER, vs], [gl.FRAGMENT_SHADER, fs]]) {
    const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s)
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error('shader: ' + gl.getShaderInfoLog(s))
    gl.attachShader(p, s)
  }
  gl.bindAttribLocation(p, 0, 'p'); gl.linkProgram(p)
  if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error('program: ' + gl.getProgramInfoLog(p))
  return { p, c: gl.getUniformLocation(p, 'c') }
}
const FS = `#version 300 es
precision mediump float; uniform vec4 c; out vec4 o; void main() { o = c; }`
// A square over the middle of the view at depth 0.5: with depthFunc LESS it lands only on a cleared depth buffer.
const flat = program(`#version 300 es
in vec2 p; void main() { gl_Position = vec4(p * 0.6, 0.0, 1.0); }`, FS)
const multi = mvExt ? program(`#version 300 es
#extension GL_OVR_multiview2 : require
layout(num_views = 2) in;
in vec2 p; void main() { gl_Position = vec4(p * 0.6 + vec2(float(gl_ViewID_OVR) * 0.1, 0.0), 0.0, 1.0); }`, FS) : null
const vao = gl.createVertexArray(); gl.bindVertexArray(vao)
gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW)
gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0)
const COLORS = [[1, 0, 0, 1], [0, 1, 0, 1], [0, 0, 1, 1]]
const px = new Uint8Array(4)

// One framebuffer per form, kept across variants (made again after a delete); its depth buffer outlives it.
const targets = {}
function target(form, w, h) {
  const t = targets[form] || (targets[form] = { fbo: null, depth: null, own: null, ownRb: null, w, h })
  if (t.fbo) return t
  t.fbo = gl.createFramebuffer(); gl.bindFramebuffer(FB, t.fbo)
  if (form === 'mv' || form === 'mvms') {
    if (!t.depth) { t.depth = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D_ARRAY, t.depth); gl.texStorage3D(gl.TEXTURE_2D_ARRAY, 1, gl.DEPTH_COMPONENT24, w, h, 2) }
    if (form === 'mv') mvExt.framebufferTextureMultiviewOVR(FB, gl.DEPTH_ATTACHMENT, t.depth, 0, 0, 2)
    else mvExt.framebufferTextureMultisampleMultiviewOVR(FB, gl.DEPTH_ATTACHMENT, t.depth, 0, SAMPLES, 0, 2)
  } else {
    if (!t.depth) {
      t.depth = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, t.depth)
      if (form === 'ms2d') msrtt.renderbufferStorageMultisampleEXT(gl.RENDERBUFFER, SAMPLES, gl.DEPTH_COMPONENT24, w, h)
      else gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH_COMPONENT24, w, h)
    }
    gl.framebufferRenderbuffer(FB, gl.DEPTH_ATTACHMENT, gl.RENDERBUFFER, t.depth)
  }
  return t
}
function attach(form, tex, layerIndex) {
  if (form === '2d') gl.framebufferTexture2D(FB, C0, gl.TEXTURE_2D, tex, 0)
  else if (form === 'ms2d') msrtt.framebufferTexture2DMultisampleEXT(FB, C0, gl.TEXTURE_2D, tex, 0, SAMPLES)
  else if (form === 'layer') gl.framebufferTextureLayer(FB, C0, tex, 0, layerIndex)
  else if (form === 'mv') mvExt.framebufferTextureMultiviewOVR(FB, C0, tex, 0, 0, 2)
  else mvExt.framebufferTextureMultisampleMultiviewOVR(FB, C0, tex, 0, SAMPLES, 0, 2)
}
function supported(form) {
  if (form === 'ms2d') return !!msrtt
  if (form === 'mv') return !!mvExt
  if (form === 'mvms') return !!(mvExt && mvExt.framebufferTextureMultisampleMultiviewOVR)
  return form === '2d' || form === 'layer'
}

const results = []
function variant(name) {
  const [form, ops = 'none'] = name.split(':')
  const v = { name, form, ops: ops.split(',').filter((o) => o !== 'none'), failed: [], checks: 0 }
  v.has = (op) => v.ops.includes(op)
  // a framebuffer made anew each frame is not one the runtime clears, nor one whose image the page replaced, nor a
  // layer at a time: those variants clear for themselves
  v.clears = v.has('clear') || v.has('delete') || v.has('replace') || v.has('rbreplace') || form === 'layer'
  return v
}
function expect(v, what, ok, detail) {
  v.checks++
  if (ok || v.failed.some((f) => f.startsWith(what))) return
  v.failed.push(`${what}${detail ? ' (' + detail + ')' : ''}`)
}
const pixel = (x, y) => { gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px); return px }
const is = (p, c) => Math.abs(p[0] - c[0] * 255) < 8 && Math.abs(p[1] - c[1] * 255) < 8 && Math.abs(p[2] - c[2] * 255) < 8 && Math.abs(p[3] - c[3] * 255) < 8

// One frame of a variant: attach, draw, the variant's ops. Answers false when there was no pose to draw for.
function drawFrame(v, frame, n, binding, layer, space) {
  const pose = frame.getViewerPose(space)
  if (!pose || !pose.views.length) return false
  const checking = n >= FRAMES - CHECKED, form = v.form, color = COLORS[n % 3]
  const first = binding.getViewSubImage(layer, pose.views[0]), tex = first.colorTexture
  const t = target(form, layer.textureWidth, layer.textureHeight)
  gl.bindFramebuffer(FB, t.fbo)
  if (checking && v.has('replace')) expect(v, "the page's own texture is still attached at the next frame", gl.getFramebufferAttachmentParameter(FB, C0, gl.FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) === t.own)
  if (checking && v.has('rbreplace')) expect(v, "the page's own renderbuffer is still attached at the next frame", gl.getFramebufferAttachmentParameter(FB, C0, gl.FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) === t.ownRb)
  gl.enable(gl.DEPTH_TEST); gl.depthFunc(gl.LESS); gl.disable(gl.SCISSOR_TEST); gl.clearColor(0, 0, 0, 0)
  const cx = first.viewport.x + (first.viewport.width >> 1), cy = first.viewport.y + (first.viewport.height >> 1)
  if (form === 'mv' || form === 'mvms') {
    attach(form, tex, 0)
    gl.viewport(0, 0, first.viewport.width, first.viewport.height)
    if (v.clears) gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
    gl.useProgram(multi.p); gl.uniform4fv(multi.c, color); gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4)
  } else if (form === 'layer') {
    gl.useProgram(flat.p); gl.uniform4fv(flat.c, color)
    for (let i = 0; i < pose.views.length; i++) {
      const sub = binding.getViewSubImage(layer, pose.views[i]), vp = sub.viewport
      attach(form, tex, sub.imageIndex)
      gl.viewport(vp.x, vp.y, vp.width, vp.height); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4)
    }
    if (checking) expect(v, 'the draw landed', is(pixel(cx, cy), color), Array.from(px).join(','))
  } else {
    attach(form, tex, 0)
    if (checking && !v.clears) expect(v, 'the image arrives cleared', is(pixel(cx, cy), [0, 0, 0, 0]), Array.from(px).join(','))
    if (v.clears) gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
    gl.useProgram(flat.p); gl.uniform4fv(flat.c, color)
    for (let i = 0; i < pose.views.length; i++) {
      const vp = binding.getViewSubImage(layer, pose.views[i]).viewport
      gl.viewport(vp.x, vp.y, vp.width, vp.height); gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4)
    }
    if (checking) expect(v, 'the draw landed (depth was cleared too)', is(pixel(cx, cy), color), Array.from(px).join(','))
  }
  let empty = false, bound = true, other = false
  for (const op of v.ops) {
    if (op === 'flush') gl.flush()
    else if (op === 'finish') gl.finish()
    else if (op === 'detach') { attach(form, null, 0); empty = true }
    else if (op === 'detach2d') { gl.framebufferTexture2D(FB, C0, gl.TEXTURE_2D, null, 0); empty = true }
    else if (op === 'rbdetach') { gl.framebufferRenderbuffer(FB, C0, gl.RENDERBUFFER, null); empty = true }
    else if (op === 'deltex') { const d = gl.createTexture(); gl.deleteTexture(d); gl.framebufferTexture2D(FB, C0, gl.TEXTURE_2D, d, 0); gl.getError() }
    else if (op === 'replace') {
      if (!t.own) { t.own = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t.own); gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 64, 64) }
      gl.framebufferTexture2D(FB, C0, gl.TEXTURE_2D, t.own, 0)
    } else if (op === 'rbreplace') {
      if (!t.ownRb) { t.ownRb = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, t.ownRb); gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, 64, 64) }
      gl.framebufferRenderbuffer(FB, C0, gl.RENDERBUFFER, t.ownRb); other = true
    } else if (op === 'unbind') { gl.bindFramebuffer(FB, null); bound = false }
    else if (op === 'delete') {
      const old = t.fbo; t.fbo = null; bound = false
      gl.deleteFramebuffer(old)
      if (checking) expect(v, 'the deleted framebuffer is gone', !gl.isFramebuffer(old) && gl.getParameter(gl.FRAMEBUFFER_BINDING) === null)
    } else if (op !== 'clear') throw new Error('no such op: ' + op)
  }
  if (checking && bound) {
    const type = gl.getFramebufferAttachmentParameter(FB, C0, gl.FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE)
    if (empty) expect(v, 'the detached point reads back empty', type === gl.NONE, 'type 0x' + type.toString(16))
    else if (!v.has('deltex')) expect(v, other ? 'the point holds the renderbuffer' : 'the point still holds a texture', type === (other ? gl.RENDERBUFFER : gl.TEXTURE), 'type 0x' + type.toString(16))
  }
  if (checking) { const e = gl.getError(); expect(v, 'no GL error', e === 0, '0x' + e.toString(16)) }
  return true
}

// One session per texture type, its variants one after the other.
async function runType(type, variants) {
  const session = await navigator.xr.requestSession('immersive-vr', { optionalFeatures: ['layers', 'local-floor'] })
  const binding = new XRWebGLBinding(session, gl)
  const layer = binding.createProjectionLayer({ textureType: type, colorFormat: gl.RGBA8 })
  session.updateRenderState({ layers: [layer] })
  const space = await session.requestReferenceSpace('local')
  log(`${type} session: layer ${layer.textureWidth}x${layer.textureHeight}, fixedFoveation ${layer.fixedFoveation}`)
  await new Promise((resolve) => {
    let index = 0, n = 0
    const onFrame = (time, frame) => {
      if (index >= variants.length) { resolve(); return }
      session.requestAnimationFrame(onFrame)
      if (session.visibilityState === 'hidden') return
      const v = variants[index]
      if (n === 0) log(`begin ${v.name}`)
      let drawn = false
      try { drawn = drawFrame(v, frame, n, binding, layer, space) } catch (e) { v.failed.push(`threw at frame ${n}: ${e && e.message}`); n = FRAMES; drawn = true }
      if (!drawn) return
      if (++n >= FRAMES) { log(`end ${v.name}: ${v.failed.length ? 'FAIL ' + v.failed.join('; ') : 'ok, ' + v.checks + ' checks'}`); results.push(v); index++; n = 0 }
    }
    session.requestAnimationFrame(onFrame)
  })
  gl.bindFramebuffer(FB, null)
  await session.end()
}

async function run() {
  const plan = (stored('plan') || DEFAULT.join(' ')).split(/\s+/).filter(Boolean).map(variant)
  const can = plan.filter((v) => supported(v.form))
  for (const v of plan) if (!supported(v.form)) log(`skipped ${v.name}: not supported here`)
  log(`plan: ${can.map((v) => v.name).join(' ')} (${FRAMES} frames each)`)
  const flatOnes = can.filter((v) => !ARRAY[v.form]), arrays = can.filter((v) => ARRAY[v.form])
  if (flatOnes.length) await runType('texture', flatOnes)
  if (arrays.length) await runType('texture-array', arrays)
  return can.length
}
let planned = 0, threw = null
try { planned = await run() } catch (e) { threw = e; log(`FAIL run (${e && e.name}: ${e && e.message})`) }
const passed = results.filter((v) => !v.failed.length).length
const ok = !threw && planned > 0 && passed === planned
log(`${ok ? 'PASS' : 'FAIL'} ${passed}/${planned}`)
globalThis.__detachResult = { ok, passed, planned, failed: results.filter((v) => v.failed.length).map((v) => v.name + ': ' + v.failed.join('; ')) }
log(ok ? 'READY' : 'FAILED')
