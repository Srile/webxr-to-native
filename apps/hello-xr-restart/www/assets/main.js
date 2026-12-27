// Two things a page can do to the frame loop and to the driver, checked on the headset; logs READY or FAILED.
//
// 1. Byte offsets WebGL cannot take. drawElements, drawElementsInstanced, drawRangeElements, vertexAttribPointer and
//    vertexAttribIPointer hand GL their offset as a pointer: negative or past 2^31 - 1 it is INVALID_VALUE (as in a
//    browser) and the driver never sees it, with or without buffers bound. copyBufferSubData and bindBufferRange
//    take numbers: negative is INVALID_VALUE, and one past 2^31 - 1 reaches GL (on the GL thread) for GL's answer.
//    Run flat, before any session, and again inside an XR frame.
// 2. session.end() while a frame is open, then a new session. Called in the frame callback itself, the runtime
//    finishes the end after the frame; called from a microtask the callback queued (a promise that settles during
//    the frame), it ends at once: the swapchain is gone before the host submits that frame. The next session is
//    asked for in the same turn (a new swapchain exists before the old frame is submitted) or from a timer.
//    XRWebGLLayer and projection-layer sessions in turn; the fourth keeps drawing three triangles per eye.
//
// A swapchain image wait that times out cannot be had from the headset on demand. `adb shell setprop
// debug.webxr.swapwaittimeout 90` makes the host leave out every 90th wait and count it as timed out: this page
// still has to reach READY, and logcat shows "xrWaitSwapchainImage: XR_TIMEOUT_EXPIRED; no image for this frame" at
// the 1st, 2nd, 4th, 8th ... such frame. With 1 no frame gets an image: the page keeps running, its draws land
// nowhere, and the projection sessions report that as INVALID_FRAMEBUFFER_OPERATION (FAILED here, by design).
// globalThis.restart = { step, fails, sessions, checks } for the inspector bridge.
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
const state = globalThis.restart = { step: 'start', fails: [], sessions: 0, checks: 0 }
const hex = (e) => '0x' + e.toString(16)
const expect = (what, want) => { const got = gl.getError(); state.checks++; if (got !== want) state.fails.push(`${what}: getError ${hex(got)}, expected ${hex(want)}`) }

const sh = (type, src) => { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s)); return s }
const prog = gl.createProgram()
gl.attachShader(prog, sh(gl.VERTEX_SHADER, `#version 300 es
layout(location = 0) in vec4 pos; layout(location = 1) in ivec4 id; uniform float lift;
void main() { gl_Position = vec4(pos.x, pos.y + lift + float(id.x) * 0.0, 0.5, 1.0); }`))
gl.attachShader(prog, sh(gl.FRAGMENT_SHADER, `#version 300 es
precision mediump float; uniform vec3 colour; out vec4 o; void main() { o = vec4(colour, 1.0); }`))
gl.linkProgram(prog); if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(prog))
const uLift = gl.getUniformLocation(prog, 'lift'), uColour = gl.getUniformLocation(prog, 'colour')
const vao = gl.createVertexArray(); gl.bindVertexArray(vao)
const verts = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, verts)
gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-0.3, -0.2, 0, 1, 0.3, -0.2, 0, 1, 0, 0.2, 0, 1]), gl.STATIC_DRAW)
gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 4, gl.FLOAT, false, 0, 0)
const ids = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, ids); gl.bufferData(gl.ARRAY_BUFFER, new Int32Array(12), gl.STATIC_DRAW)
gl.enableVertexAttribArray(1); gl.vertexAttribIPointer(1, 4, gl.INT, 0, 0)
const index = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, index); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, new Uint16Array([0, 1, 2]), gl.STATIC_DRAW)
gl.bindVertexArray(null); gl.bindBuffer(gl.ARRAY_BUFFER, null)
const spare = gl.createBuffer(); gl.bindBuffer(gl.COPY_READ_BUFFER, spare); gl.bufferData(gl.COPY_READ_BUFFER, 64, gl.STATIC_DRAW); gl.bindBuffer(gl.COPY_READ_BUFFER, null)

const BAD = [-1, -4096, -(2 ** 40), 2 ** 31, 2 ** 33, 2 ** 40, 2 ** 53]
// Every pointer-typed offset with every bad value: INVALID_VALUE, nothing drawn, the attribute's offset as it was.
function offsets(where, bound) {
  while (gl.getError() !== gl.NO_ERROR) { /* start clean */ }
  gl.useProgram(prog)
  if (bound) { gl.bindVertexArray(vao); gl.bindBuffer(gl.ARRAY_BUFFER, verts) } else { gl.bindVertexArray(null); gl.bindBuffer(gl.ARRAY_BUFFER, null) }
  const tag = `${where}, ${bound ? 'buffers bound' : 'no buffer bound'}`
  for (const off of BAD) {
    gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_SHORT, off); expect(`drawElements offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.drawElementsInstanced(gl.TRIANGLES, 3, gl.UNSIGNED_SHORT, off, 1); expect(`drawElementsInstanced offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.drawRangeElements(gl.TRIANGLES, 0, 2, 3, gl.UNSIGNED_SHORT, off); expect(`drawRangeElements offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.vertexAttribPointer(0, 4, gl.FLOAT, false, 0, off); expect(`vertexAttribPointer offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.vertexAttribIPointer(1, 4, gl.INT, 0, off); expect(`vertexAttribIPointer offset ${off} (${tag})`, gl.INVALID_VALUE)
  }
  for (const loc of [0, 1]) {
    const at = gl.getVertexAttribOffset(loc, gl.VERTEX_ATTRIB_ARRAY_POINTER); state.checks++
    if (at !== 0) state.fails.push(`attribute ${loc}'s offset is ${at} after the refused calls (${tag})`)
  }
  expect(`after the offsets (${tag})`, gl.NO_ERROR)
  if (!bound) return
  // the numbers: negative refused here; too wide for the GL thread's ring, GL itself answers (64 bytes: out of range)
  gl.bindBuffer(gl.COPY_READ_BUFFER, spare); gl.bindBuffer(gl.COPY_WRITE_BUFFER, spare)
  for (const off of [-1, -(2 ** 40)]) {
    gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, off, 32, 8); expect(`copyBufferSubData read offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, 0, 32, off); expect(`copyBufferSubData size ${off} (${tag})`, gl.INVALID_VALUE)
    gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, spare, off, 16); expect(`bindBufferRange offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, spare, 0, off); expect(`bindBufferRange size ${off} (${tag})`, gl.INVALID_VALUE)
  }
  for (const off of [2 ** 31, 2 ** 33]) {
    gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, off, 32, 8); expect(`copyBufferSubData read offset ${off} (${tag})`, gl.INVALID_VALUE)
    gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, 0, 32, off); expect(`copyBufferSubData size ${off} (${tag})`, gl.INVALID_VALUE)
  }
  gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, 0, 32, 8); expect(`a copy within the buffer (${tag})`, gl.NO_ERROR)
  gl.bindBufferBase(gl.UNIFORM_BUFFER, 0, null); gl.bindBuffer(gl.COPY_READ_BUFFER, null); gl.bindBuffer(gl.COPY_WRITE_BUFFER, null)
  gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_SHORT, 0); expect(`a draw with offset 0 (${tag})`, gl.NO_ERROR)
}

const COLOURS = [[1, 0.2, 0.2], [0.2, 1, 0.2], [0.3, 0.4, 1], [1, 0.9, 0.2]]
// One session of `kind` ('webgl' | 'projection'). Draws `frames` frames and ends itself inside the last one
// (`how`: 'callback' | 'microtask'; frames = 0: never ends); resolves once the session has ended.
async function run(kind, nth, frames, how) {
  state.step = `session ${nth + 1} (${kind}): requestSession`
  const session = await navigator.xr.requestSession('immersive-vr')
  state.sessions++
  let binding = null, layer = null, fbo = null
  if (kind === 'webgl') { layer = new XRWebGLLayer(session, gl); session.updateRenderState({ baseLayer: layer }) }
  else { binding = new XRWebGLBinding(session, gl); layer = binding.createProjectionLayer(); session.updateRenderState({ layers: [layer] }); fbo = gl.createFramebuffer() }
  const space = await session.requestReferenceSpace('local')
  state.step = `session ${nth + 1} (${kind}): first frame`
  return new Promise((resolve) => {
    let n = 0, ended = false
    session.addEventListener('end', () => { ended = true; if (fbo) gl.deleteFramebuffer(fbo); resolve() })
    session.requestAnimationFrame(function tick(t, frame) {
      if (ended) { state.fails.push(`session ${nth + 1}: a frame callback after its end`); return }
      session.requestAnimationFrame(tick)
      const pose = frame.getViewerPose(space); if (!pose) return
      if (n === 10) { offsets(`in an XR frame of session ${nth + 1}`, true); offsets(`in an XR frame of session ${nth + 1}`, false) }
      gl.useProgram(prog); gl.bindVertexArray(vao); gl.uniform3fv(uColour, COLOURS[nth % 4])
      gl.bindFramebuffer(gl.FRAMEBUFFER, kind === 'webgl' ? layer.framebuffer : fbo)
      for (const view of pose.views) {
        let vp
        if (kind === 'webgl') vp = layer.getViewport(view)
        else { const sub = binding.getViewSubImage(layer, view); vp = sub.viewport; gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, sub.colorTexture, 0) }
        gl.viewport(vp.x, vp.y, vp.width, vp.height)
        if (view === pose.views[0]) { gl.clearColor(0.05, 0.05, 0.08, 1); gl.clear(gl.COLOR_BUFFER_BIT) }
        for (let i = -1; i <= 1; i++) { gl.uniform1f(uLift, i * 0.5); gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_SHORT, 0) }
      }
      n++; state.step = `session ${nth + 1} (${kind}): frame ${n}`
      if (n === 30) { const e = gl.getError(); if (e !== gl.NO_ERROR) state.fails.push(`session ${nth + 1} (${kind}): getError ${hex(e)} after 30 frames`) }
      if (frames > 0 && n === frames) {
        state.step = `session ${nth + 1} (${kind}): end() in frame ${n}, from ${how === 'microtask' ? 'a microtask' : 'the callback'}`
        if (how === 'microtask') queueMicrotask(() => session.end()); else session.end()
      }
      if (frames === 0 && n === 30) done()
    })
  })
}
let reported = false
function done(why) {
  if (reported) return; reported = true
  if (why) state.fails.push(why)
  if (state.fails.length) console.log(`FAILED: ${state.fails.length} of ${state.checks} checks: ${state.fails.slice(0, 8).join('; ')}`)
  else console.log(`READY: ${state.checks} offset checks gave the expected GL error; ${state.sessions} sessions, three ended inside a frame (one in its callback, two from a microtask), the fourth draws`)
}
setTimeout(() => done(`stuck at "${state.step}" after 40 s`), 40000)
try {
  offsets('flat', true); offsets('flat', false)
  await run('webgl', 0, 45, 'callback')           // each next session is asked for in the turn the last one ends...
  await run('projection', 1, 45, 'microtask')
  await run('webgl', 2, 45, 'microtask')
  await new Promise((r) => setTimeout(r, 300))    // ...but the last, from a timer, frames later
  await run('projection', 3, 0)
} catch (e) { done(`${state.step}: ${e && e.stack || e}`) }
