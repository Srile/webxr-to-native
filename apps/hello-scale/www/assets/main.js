// The dynamic scale (host.json xr.perf.dynamicScale; README): a head-locked test card drawn into exactly the viewport
// WebXR hands out each frame, over a magenta clear of the whole framebuffer. Shown right, the card fills each eye at
// any scale: its coloured border on all four sides in the eye buffer (bridge.mjs shot --eye), its cross in the centre
// of the view, no magenta anywhere. A rect submitted that is not the one drawn into shows magenta or a cut card.
//
// ?layer= (host.json web.query) or setMode() over the bridge picks how the page draws:
//   webgl         XRWebGLLayer, antialias (4x multisampled render to texture)       webgl-noaa   without
//   proj          projection layer, texture-array, one framebuffer per eye         proj-sbs     one side-by-side texture
//   proj-mv       projection layer, OVR_multiview2, both eyes in one pass           proj-mv-msaa OCULUS_multiview, 4x
// Knobs over the bridge: load = n (fragment shader iterations: GPU time), spin = ms (busy JS per frame: a CPU-bound
// page), hitch(ms) (one long frame), card = 'checker' (a one-pixel checkerboard: the eye buffer shows where
// foveation lowers the shading rate), foveation(0..1) (the layer's fixedFoveation). A fixed scale without a repack:
// adb shell setprop debug.webxr.scale 0.8.
// Logs READY with what it checked, or FAILED with what was wrong; a line whenever its viewports change.
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true, antialias: false })
const fail = (why) => { if (!state.failed) { state.failed = why; console.log('FAILED ' + why) } }
const state = globalThis.__scale = { mode: '', frames: 0, viewport: null, changes: 0, failed: null, ready: false }
globalThis.load = 0; globalThis.spin = 0; globalThis.card = 'card'
let hitchMs = 0; globalThis.hitch = (ms) => { hitchMs = ms }
const FS = `precision highp float; in vec2 uv; flat in int eye; out vec4 o; uniform int uChecker, uIter;
void main() {
  vec3 c;
  if (uChecker == 1) { ivec2 p = ivec2(gl_FragCoord.xy); c = vec3(float((p.x + p.y) & 1)); }
  else {
    vec2 d = uv - 0.5; float r = length(d);
    c = 0.1 + 0.3 * vec3(uv.x, uv.y, 1.0 - uv.x);
    if (fract(uv.x * 16.0) > 0.96 || fract(uv.y * 16.0) > 0.96) c = vec3(0.55);            // a 16 x 16 grid
    if (abs(fract(r * 20.0) - 0.5) < 0.04) c = vec3(0.9, 0.9, 0.2);                         // rings every 5% of the view
    if (max(abs(d.x), abs(d.y)) < 0.06) c = vec3(step(0.5, fract(uv.x * 400.0)));           // fine stripes: sharpness
    if (min(abs(d.x), abs(d.y)) < 0.003 && max(abs(d.x), abs(d.y)) < 0.12) c = eye == 0 ? vec3(1.0) : vec3(0.0, 1.0, 1.0);  // the cross: white left, cyan right
    if (uv.x < 0.03125) c = vec3(1.0, 0.0, 0.0); else if (uv.x > 0.96875) c = vec3(0.0, 1.0, 0.0);  // left red, right green
    if (uv.y < 0.03125) c = vec3(1.0, 1.0, 0.0); else if (uv.y > 0.96875) c = vec3(0.0, 0.0, 1.0);  // bottom yellow, top blue
  }
  float acc = 0.0; for (int i = 0; i < uIter; i++) acc += sin(float(i) * 0.37 + uv.x * 13.0 + acc) * cos(float(i) * 0.11 + uv.y * 7.0);
  o = vec4(c + acc * 1e-6, 1.0);
}`
const VS = (mv) => `#version 300 es
${mv ? '#extension GL_OVR_multiview2 : require\nlayout(num_views = 2) in;' : 'uniform int uEye;'}
out vec2 uv; flat out int eye;
void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); uv = p; eye = ${mv ? 'int(gl_ViewID_OVR)' : 'uEye'}; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }`
function program(mv) {
  const p = gl.createProgram()
  for (const [type, src] of [[gl.VERTEX_SHADER, VS(mv)], [gl.FRAGMENT_SHADER, '#version 300 es\n' + (mv ? '#extension GL_OVR_multiview2 : require\n' : '') + FS]]) {
    const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s)
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s)); gl.attachShader(p, s)
  }
  gl.linkProgram(p); if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p))
  return { p, eye: gl.getUniformLocation(p, 'uEye'), checker: gl.getUniformLocation(p, 'uChecker'), iter: gl.getUniformLocation(p, 'uIter') }
}
const vao = gl.createVertexArray()
function draw(prog, vp, eye) {
  gl.viewport(vp.x, vp.y, vp.width, vp.height)
  gl.useProgram(prog.p); if (prog.eye) gl.uniform1i(prog.eye, eye)
  gl.uniform1i(prog.checker, globalThis.card === 'checker' ? 1 : 0); gl.uniform1i(prog.iter, globalThis.load | 0)
  gl.bindVertexArray(vao); gl.drawArrays(gl.TRIANGLES, 0, 3)
}
const clearAll = () => { gl.disable(gl.SCISSOR_TEST); gl.disable(gl.DEPTH_TEST); gl.clearColor(1, 0, 1, 1); gl.clear(gl.COLOR_BUFFER_BIT) }
const busy = (ms) => { const t = performance.now(); while (performance.now() - t < ms); }

let session = null
async function start(mode) {
  state.mode = mode; state.frames = 0; state.viewport = null; state.changes = 0; state.failed = null; state.ready = false
  const mv = mode.startsWith('proj-mv'), single = program(false), multi = mv ? program(true) : null  // throws where there is no multiview
  session = await navigator.xr.requestSession('immersive-vr', { optionalFeatures: ['layers'] })
  const space = await session.requestReferenceSpace('local')
  let layer = null, binding = null, fbos = [], attached = null, fullW = 0, fullH = 0
  if (mode.startsWith('webgl')) {
    layer = new XRWebGLLayer(session, gl, { antialias: mode === 'webgl' }); session.updateRenderState({ baseLayer: layer })
    fullW = layer.framebufferWidth / 2; fullH = layer.framebufferHeight
  } else {
    binding = new XRWebGLBinding(session, gl)
    layer = binding.createProjectionLayer({ textureType: mode === 'proj-sbs' ? 'texture' : 'texture-array', depthFormat: 0 })
    session.updateRenderState({ layers: [layer] })
    fbos = [gl.createFramebuffer(), gl.createFramebuffer()]
  }
  const attach = (sub0) => {  // once per colorTexture object: the host re-points it at each frame's image
    attached = sub0.colorTexture
    if (mv) {
      const msaa = mode === 'proj-mv-msaa', ext = gl.getExtension(msaa ? 'OCULUS_multiview' : 'OVR_multiview2')
      if (!ext) return fail(`${msaa ? 'OCULUS_multiview' : 'OVR_multiview2'} is missing`)
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbos[0])
      if (msaa) ext.framebufferTextureMultisampleMultiviewOVR(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, attached, 0, 4, 0, 2)
      else ext.framebufferTextureMultiviewOVR(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, attached, 0, 0, 2)
    } else for (let i = 0; i < 2; i++) {
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbos[i])
      if (mode === 'proj-sbs') gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, attached, 0)
      else gl.framebufferTextureLayer(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, attached, 0, i)
    }
  }
  globalThis.foveation = (v) => { layer.fixedFoveation = v; return layer.fixedFoveation }
  const mine = session
  session.requestAnimationFrame(function tick(t, frame) {
    if (session !== mine) return
    session.requestAnimationFrame(tick)
    const pose = frame.getViewerPose(space); if (!pose || pose.views.length < 2) return
    if (hitchMs > 0) { busy(hitchMs); hitchMs = 0 }
    if (globalThis.spin > 0) busy(globalThis.spin)
    const subs = binding ? pose.views.map((v) => binding.getViewSubImage(layer, v)) : null
    const vps = binding ? subs.map((s) => s.viewport) : pose.views.map((v) => layer.getViewport(v))
    if (binding) { if (subs[0].colorTexture !== attached) attach(subs[0]); fullW = mode === 'proj-sbs' ? subs[0].colorTextureWidth / 2 : subs[0].colorTextureWidth; fullH = subs[0].colorTextureHeight }
    // what this page may count on, at any scale: both eyes the same size, each inside its own image
    const [l, r] = vps, sbs = !binding || mode === 'proj-sbs'
    if (l.width !== r.width || l.height !== r.height || l.y !== r.y) fail(`the eyes differ: ${l.width}x${l.height} and ${r.width}x${r.height}`)
    if (l.width < 1 || l.x < 0 || l.y < 0 || l.x + l.width > fullW || l.y + l.height > fullH) fail(`left viewport ${l.x},${l.y} ${l.width}x${l.height} outside its ${fullW}x${fullH} image`)
    if (r.x - (sbs ? fullW : 0) !== l.x) fail(`right viewport x ${r.x} against left ${l.x}`)
    const perf = globalThis.__hostXrPerf
    if (perf && (perf.renderW !== l.width || perf.renderH !== l.height)) fail(`__hostXrPerf says ${perf.renderW}x${perf.renderH}, the viewport ${l.width}x${l.height}`)
    const key = `${l.x},${l.y} ${l.width}x${l.height}`
    if (key !== state.viewport) { state.viewport = key; state.changes++; console.log(`viewport ${key} of ${fullW}x${fullH} (scale ${(l.width / fullW).toFixed(3)}) at frame ${state.frames}`) }
    if (!binding) { gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); clearAll(); draw(single, l, 0); draw(single, r, 1) }
    else if (mv) { gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbos[0]); clearAll(); draw(multi, l, 0) }
    else if (mode === 'proj-sbs') { gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbos[0]); clearAll(); draw(single, l, 0); draw(single, r, 1) }
    else for (let i = 0; i < 2; i++) { gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbos[i]); clearAll(); draw(single, vps[i], i) }
    if (++state.frames === 60 && !state.failed) {
      const err = gl.getError()
      if (err) fail(`GL error 0x${err.toString(16)}`)
      else { state.ready = true; console.log(`READY layer=${mode} viewport ${key} of ${fullW}x${fullH}, both eyes alike and inside their image${perf ? `, __hostXrPerf scale ${perf.scale} gpu ${perf.appGpuTimeMs.toFixed(2)} ms` : ', no __hostXrPerf'}`) }
    }
  })
}
// Another way of drawing in the same run: the session ends and a new one starts.
globalThis.setMode = async (mode) => { const old = session; session = null; if (old) await old.end(); await start(mode); return mode }
start(new URLSearchParams(location.search).get('layer') || 'webgl').catch((e) => fail(String(e && e.stack || e)))
