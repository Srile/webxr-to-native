// gl.programCache (host/gl/program_cache.h): what a page can see of its shaders and programs must not depend on
// whether a program was linked from its shaders or loaded from the driver's binary. This page builds a set of
// programs, checks each against what WebGL promises (compile and link status, logs, reflection, attribute bindings,
// uniform blocks, default uniform values, the "link uses the last compiled source" rule), draws a quad with each, and
// logs READY or FAILED with the cache's counters.
// With the cache active it then builds every program a second time, after the first binaries reached the folder: those
// links are loads, and their reflection must be the first build's to the last location. The reflection's hash is
// also kept in localStorage and compared on the next launch (fresh links in one launch, loads in the next).
// The picture has no time in it, so shots of two launches can be compared exactly.
//   adb shell setprop debug.webxr.programcache 0|1   # one APK for both sides
// globalThis.report (bridge: eval 'JSON.stringify(report)') has the timings and the reflection of every program.
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
const N = globalThis.__native
const stats = () => (N && typeof N.shaderCacheStats === 'function' ? N.shaderCacheStats() : null)
const fails = []
const check = (ok, what) => { if (!ok && !fails.includes(what)) fails.push(what) }
const VS = gl.VERTEX_SHADER, FS = gl.FRAGMENT_SHADER
const shader = (type, src) => { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); return s }
const attach = (vs, fs, bind) => { const p = gl.createProgram(); gl.attachShader(p, vs); gl.attachShader(p, fs); for (const n in bind) gl.bindAttribLocation(p, bind[n], n); return p }
const link = (vs, fs, bind) => { const p = attach(vs, fs, bind); gl.linkProgram(p); return p }
const linked = (p) => gl.getProgramParameter(p, gl.LINK_STATUS)

// Everything the page can read back about a linked program, as plain data; raw: the host's own record with the
// numeric locations (without the shader objects' names, which differ between two builds).
function describe(p) {
  const d = { linked: linked(p), log: gl.getProgramInfoLog(p), attribs: [], uniforms: [], blocks: [], raw: null }
  if (!d.linked) return d
  for (let i = 0, n = gl.getProgramParameter(p, gl.ACTIVE_ATTRIBUTES); i < n; i++) { const a = gl.getActiveAttrib(p, i); d.attribs.push([a.name, a.type, a.size, gl.getAttribLocation(p, a.name)]) }
  const nu = gl.getProgramParameter(p, gl.ACTIVE_UNIFORMS), all = Array.from({ length: nu }, (_, i) => i)
  const block = nu ? gl.getActiveUniforms(p, all, gl.UNIFORM_BLOCK_INDEX) : [], offset = nu ? gl.getActiveUniforms(p, all, gl.UNIFORM_OFFSET) : []
  for (let i = 0; i < nu; i++) {
    const u = gl.getActiveUniform(p, i), loc = gl.getUniformLocation(p, u.name)
    let v = loc ? gl.getUniform(p, loc) : null; if (v && typeof v === 'object') v = Array.from(v)
    d.uniforms.push([u.name, u.type, u.size, block[i], offset[i], loc !== null, v])
  }
  for (let i = 0, n = gl.getProgramParameter(p, gl.ACTIVE_UNIFORM_BLOCKS); i < n; i++) {
    const name = gl.getActiveUniformBlockName(p, i), q = (e) => gl.getActiveUniformBlockParameter(p, i, e)
    d.blocks.push([name, gl.getUniformBlockIndex(p, name), q(gl.UNIFORM_BLOCK_BINDING), q(gl.UNIFORM_BLOCK_DATA_SIZE), Array.from(q(gl.UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES)),
      q(gl.UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER), q(gl.UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER)])
  }
  if (N && N.gl && typeof N.gl.programInfo === 'function' && p._name) { const r = N.gl.programInfo(p._name, 0); d.raw = r.slice(0, r.length - 3 * r[7]) }
  return d
}
const uniformNames = (d) => d.uniforms.map(u => u[0]).sort().join(' ')
const locOf = (d, name) => (d.attribs.find(a => a[0] === name) ?? [])[3]

// ---- the shaders -------------------------------------------------------------------------------------------------
const QUAD = 'gl_Position = vec4(position * cell.zw + cell.xy, 0.5, 1.0);'
const FLAT_FS = `#version 300 es
precision mediump float; in vec3 vColor; out vec4 o; void main() { o = vec4(vColor, 1.0); }`
const flatVs = (uniform, rgb, salt = '') => `#version 300 es
in vec2 position; uniform vec4 cell; uniform float ${uniform}; out vec3 vColor;
void main() { vColor = vec3(${rgb}) * ${uniform}${salt}; ${QUAD} }`
// Changes a text and nothing in the picture; another one every launch.
const launch = Date.now() % 1e8
const salt = (k) => ` + 0.0 * ${(launch * 10 + k).toFixed(1)}`
const BASIC_VS = `#version 300 es
in vec2 position; in vec2 uv; in vec4 tint;
uniform vec4 cell; uniform mat4 mvp; uniform vec3 offsets[4];
out vec2 vUv; out vec4 vTint;
void main() { vUv = uv + position; vTint = tint; vec3 o = offsets[0] + offsets[1] + offsets[2] + offsets[3]; gl_Position = mvp * vec4(position * cell.zw + cell.xy + o.xy, 0.5, 1.0); }`
const BASIC_FS = `#version 300 es
precision mediump float;
struct Light { vec3 dir; float power; };
uniform sampler2D map; uniform sampler2D mask; uniform Light light; uniform float gain;
in vec2 vUv; in vec4 vTint; out vec4 o;
void main() { o = vec4((vTint.rgb + texture(map, vUv).rgb * texture(mask, vUv).g) * gain + light.dir * light.power, 1.0); }`
const BLOCKS_VS = `#version 300 es
layout(std140) uniform Camera { mat4 view; mat4 proj; vec3 eye; float near; };
layout(std140) uniform Model { mat4 world; vec4 colors[3]; };
in vec2 position; uniform vec4 cell; out vec4 vColor;
void main() { vColor = colors[0] + colors[1] + colors[2] + vec4(eye, near); gl_Position = proj * view * world * vec4(position * cell.zw + cell.xy, 0.5, 1.0); }`
const BLOCKS_FS = `#version 300 es
precision mediump float;
layout(std140) uniform Fog { vec4 fogColor; float density; };
in vec4 vColor; out vec4 o; void main() { o = vec4(mix(vColor.rgb, fogColor.rgb, density), 1.0); }`
// A material-sized pair, different for every k: the cost of a real compile and link, and 24 distinct binaries.
const bulkVs = (k) => `#version 300 es
in vec2 position; uniform vec4 cell; uniform mat4 model; uniform vec3 wave[4];
out vec2 vUv; out vec3 vN;
${Array.from({ length: 6 }, (_, i) => `vec3 bend${i}(vec3 p) { return p + ${(0.01 * (i + 1)).toFixed(3)} * sin(p.yzx * ${(k + i + 2).toFixed(1)} + wave[${i % 4}]); }`).join('\n')}
void main() { vec3 p = vec3(position, 0.0); ${Array.from({ length: 6 }, (_, i) => `p = bend${i}(p);`).join(' ')}
  vUv = position * 0.5 + 0.5; vN = normalize(vec3(p.xy * 0.3, 1.0)); gl_Position = model * vec4(position * cell.zw + cell.xy, 0.5, 1.0); }`
const bulkFs = (k) => `#version 300 es
precision highp float;
uniform vec3 lightDir[4]; uniform vec3 lightColor[4]; uniform float rough; uniform sampler2D map;
in vec2 vUv; in vec3 vN; out vec4 o;
float hash(vec2 p) { return fract(sin(dot(p, vec2(${(12.9898 + k).toFixed(4)}, 78.233))) * 43758.5453); }
float noise(vec2 p) { vec2 i = floor(p), f = fract(p); f = f * f * (3.0 - 2.0 * f);
  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x), mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)), f.x), f.y); }
${Array.from({ length: 10 }, (_, i) => `float layer${i}(vec2 p) { float a = 0.5, s = 0.0; for (int n = 0; n < ${3 + (k + i) % 4}; n++) { s += a * noise(p); p = p * ${(2.0 + 0.03 * i).toFixed(2)} + ${(0.1 * (k + 1)).toFixed(2)}; a *= 0.5; } return s; }`).join('\n')}
vec3 shade(vec3 n, vec3 l, vec3 c, float r) { float d = max(dot(n, normalize(l + vec3(0.001))), 0.0); vec3 h = normalize(l + vec3(0.0, 0.0, 1.0)); return c * (d + pow(max(dot(n, h), 0.0), mix(64.0, 4.0, r))); }
void main() {
  float t = 0.0; ${Array.from({ length: 10 }, (_, i) => `t += layer${i}(vUv * ${(3 + i + k % 5).toFixed(1)}) * ${(0.1 + 0.01 * i).toFixed(2)};`).join(' ')}
  vec3 c = vec3(0.0); for (int i = 0; i < 4; i++) c += shade(vN, lightDir[i], lightColor[i], rough);
  vec3 base = 0.5 + 0.5 * cos(vec3(0.0, 2.1, 4.2) + ${(k * 0.37).toFixed(2)} + t * 3.0);
  o = vec4(base * (0.35 + c) + texture(map, vUv).rgb * 0.1, 1.0); }`
const BULK = globalThis.HELLO_PROGRAM_CACHE_BULK ?? 24  // a boot script (web.inject) can ask for more: how the cache scales

// ---- one build of everything, with the checks that hold however a program came to be --------------------------
function build(tag, round = 0) {
  const out = { desc: {}, draw: [], bulkMs: 0 }
  const keep = (name, p, setup) => { const d = out.desc[name] = describe(p); check(d.linked, `${tag}: ${name} did not link: ${d.log}`); if (setup) out.draw.push({ name, p, setup }); return d }

  // Material-sized programs, timed from the first shaderSource to the last link status.
  const t0 = performance.now(), bulk = []
  for (let k = 0; k < BULK; k++) bulk.push(link(shader(VS, bulkVs(k)), shader(FS, bulkFs(k))))
  let all = true; for (const p of bulk) all = linked(p) && all
  out.bulkMs = performance.now() - t0; check(all, `${tag}: a bulk program did not link`)
  bulk.forEach((p, k) => keep(`bulk${k}`, p, () => {
    gl.uniformMatrix4fv(gl.getUniformLocation(p, 'model'), false, [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
    gl.uniform3fv(gl.getUniformLocation(p, 'lightDir[0]'), [0.3, 0.5, 0.8, -0.6, 0.2, 0.7, 0, -0.7, 0.7, 0.9, 0, 0.4])
    gl.uniform3fv(gl.getUniformLocation(p, 'lightColor[0]'), [0.5, 0.45, 0.4, 0.1, 0.2, 0.4, 0.2, 0.1, 0.1, 0.1, 0.3, 0.1])
    gl.uniform1f(gl.getUniformLocation(p, 'rough'), 0.2 + 0.03 * k)
  }))

  // Attribute bindings, default uniform values, a relink after the bindings changed.
  {
    const p = link(shader(VS, BASIC_VS), shader(FS, BASIC_FS), { position: 3, uv: 5, tint: 1 })
    let d = describe(p)
    check(locOf(d, 'position') === 3 && locOf(d, 'uv') === 5 && locOf(d, 'tint') === 1, `${tag}: basic: attribute locations ${JSON.stringify(d.attribs)}`)
    check(uniformNames(d) === 'cell gain light.dir light.power map mask mvp offsets[0]', `${tag}: basic: uniforms "${uniformNames(d)}"`)
    check(d.uniforms.every(u => u[5]) && gl.getUniformLocation(p, 'offsets[2]') !== null && gl.getUniformLocation(p, 'nope') === null, `${tag}: basic: uniform locations`)
    check(gl.getUniform(p, gl.getUniformLocation(p, 'map')) === 0 && gl.getUniform(p, gl.getUniformLocation(p, 'mask')) === 0 && gl.getUniform(p, gl.getUniformLocation(p, 'gain')) === 0, `${tag}: basic: uniforms are not at their defaults after the link`)
    gl.useProgram(p); gl.uniform1i(gl.getUniformLocation(p, 'mask'), 1); gl.uniform1f(gl.getUniformLocation(p, 'gain'), 2.5)
    check(gl.getUniform(p, gl.getUniformLocation(p, 'mask')) === 1 && gl.getUniform(p, gl.getUniformLocation(p, 'gain')) === 2.5, `${tag}: basic: uniform values do not read back`)
    gl.bindAttribLocation(p, 7, 'position'); gl.linkProgram(p); d = describe(p)
    check(d.linked && locOf(d, 'position') === 7 && locOf(d, 'uv') === 5, `${tag}: basic: after the relink position is at ${locOf(d, 'position')}`)
    check(gl.getUniform(p, gl.getUniformLocation(p, 'gain')) === 0 && gl.getUniform(p, gl.getUniformLocation(p, 'mask')) === 0, `${tag}: basic: the relink kept uniform values`)
    keep('basic', p, () => {
      gl.uniformMatrix4fv(gl.getUniformLocation(p, 'mvp'), false, [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
      gl.uniform1i(gl.getUniformLocation(p, 'mask'), 0); gl.uniform1f(gl.getUniformLocation(p, 'gain'), 0.8)
      gl.uniform3f(gl.getUniformLocation(p, 'light.dir'), 0.2, 0.1, 0.3); gl.uniform1f(gl.getUniformLocation(p, 'light.power'), 0.5)
    })
    // The same shaders, the first bindings again: another program than the relinked one.
    const q = link(shader(VS, BASIC_VS), shader(FS, BASIC_FS), { position: 3, uv: 5, tint: 1 })
    check(locOf(keep('basic-first-bindings', q), 'position') === 3, `${tag}: basic: the first bindings give position ${gl.getAttribLocation(q, 'position')}`)
  }

  // Uniform blocks: indices, bindings (0 after a link), std140 sizes and offsets.
  {
    const p = link(shader(VS, BLOCKS_VS), shader(FS, BLOCKS_FS)), d = keep('blocks', p, () => {})
    const blk = (n) => d.blocks.find(b => b[0] === n) ?? [], off = (n) => (d.uniforms.find(u => u[0] === n) ?? [])[4]
    check(d.blocks.length === 3 && new Set(d.blocks.map(b => b[1])).size === 3 && d.blocks.every((b, i) => b[1] === i), `${tag}: blocks: indices ${JSON.stringify(d.blocks.map(b => [b[0], b[1]]))}`)
    check(d.blocks.every(b => b[2] === 0), `${tag}: blocks: bindings are not 0 after the link: ${JSON.stringify(d.blocks.map(b => b[2]))}`)
    // Fog: a driver may or may not pad after the last member.
    check(blk('Camera')[3] === 144 && blk('Model')[3] === 112 && blk('Fog')[3] >= 20 && blk('Fog')[3] <= 32, `${tag}: blocks: sizes ${JSON.stringify(d.blocks.map(b => [b[0], b[3]]))}`)
    check(off('view') === 0 && off('proj') === 64 && off('eye') === 128 && off('near') === 140 && off('world') === 0 && off('colors[0]') === 64 && off('fogColor') === 0 && off('density') === 16, `${tag}: blocks: offsets`)
    check(blk('Camera')[5] && !blk('Camera')[6] && blk('Fog')[6] && !blk('Fog')[5], `${tag}: blocks: referenced-by flags`)
    const ids = ['Camera', 'Model', 'Fog'].map(n => gl.getUniformBlockIndex(p, n))
    ids.forEach((id, i) => gl.uniformBlockBinding(p, id, i + 1))
    check(ids.every((id, i) => gl.getActiveUniformBlockParameter(p, id, gl.UNIFORM_BLOCK_BINDING) === i + 1), `${tag}: blocks: uniformBlockBinding does not read back`)
    const one = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    const data = [new Float32Array([...one, ...one, 0.1, 0.05, 0.0, 0.1]), new Float32Array([...one, 0.3, 0.1, 0.1, 0, 0.1, 0.3, 0.1, 0, 0.1, 0.1, 0.3, 0]), new Float32Array([0.9, 0.9, 1.0, 1, 0.25, 0, 0, 0])]
    data.forEach((a, i) => { const b = gl.createBuffer(); gl.bindBuffer(gl.UNIFORM_BUFFER, b); gl.bufferData(gl.UNIFORM_BUFFER, a, gl.STATIC_DRAW); gl.bindBufferBase(gl.UNIFORM_BUFFER, i + 1, b) })
  }

  // A shader that does not compile: GL's status and log, and a link that fails with a log.
  {
    const bad = shader(FS, `#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(undeclared, 1.0) }`), vs = shader(VS, flatVs('level', '1.0, 1.0, 1.0'))
    check(gl.getShaderParameter(bad, gl.COMPILE_STATUS) === false && gl.getShaderInfoLog(bad).length > 0, `${tag}: failing: compile status ${gl.getShaderParameter(bad, gl.COMPILE_STATUS)}, log "${gl.getShaderInfoLog(bad)}"`)
    check(gl.getShaderParameter(vs, gl.COMPILE_STATUS) === true && typeof gl.getShaderInfoLog(vs) === 'string', `${tag}: failing: the good shader's status`)
    const p = link(vs, bad); check(linked(p) === false && typeof gl.getProgramInfoLog(p) === 'string', `${tag}: failing: the program linked`)
    // The same without asking the shader first: three.js only looks at the program.
    const q = link(shader(VS, flatVs('level', '1.0, 1.0, 1.0')), shader(FS, `#version 300 es\nprecision mediump float; out vec4 o; void main() { o = nothing; }`))
    check(linked(q) === false, `${tag}: failing: a program with a broken shader linked`)
    check(gl.getShaderParameter(gl.getAttachedShaders(q)[1], gl.COMPILE_STATUS) === false && gl.getShaderInfoLog(gl.getAttachedShaders(q)[1]).length > 0, `${tag}: failing: status and log after the failed link`)
  }

  // A link uses the last COMPILED source: text B set after compiling A, not compiled, is not what links.
  // The texts are new every launch (and every round). Adreno's own program cache goes by the text a shader holds
  // at the link, not by the text it compiled: a pair of texts it has met in this role before links as the wrong
  // program, or not at all, with this host's cache or without it (Quest 3, V@0837: seen on main). So only the first
  // meeting is checked.
  {
    const A = flatVs('uA', '0.9, 0.25, 0.1', salt(round + 1)), B = flatVs('uB', '0.1, 0.3, 0.9', salt(round + 1))
    const vs = shader(VS, A); gl.shaderSource(vs, B)
    const p = link(vs, shader(FS, FLAT_FS)), d = keep('stale-source', p, () => gl.uniform1f(gl.getUniformLocation(p, 'uA'), 1))
    check(gl.getShaderSource(vs) === B, `${tag}: stale-source: getShaderSource is not the new text`)
    check(d.linked && gl.getUniformLocation(p, 'uA') !== null && gl.getUniformLocation(p, 'uB') === null, `${tag}: stale-source: linked "${uniformNames(d)}" (the compiled text has uA)`)
    // ... also when the first text was really compiled before the second was set.
    const A2 = flatVs('uA', '0.9, 0.25, 0.1', salt(round + 2)), B2 = flatVs('uB', '0.1, 0.3, 0.9', salt(round + 2))
    const vs2 = shader(VS, A2); check(gl.getShaderParameter(vs2, gl.COMPILE_STATUS) === true, `${tag}: stale-source: status before the link`); gl.shaderSource(vs2, B2)
    const p2 = link(vs2, shader(FS, FLAT_FS)); check(gl.getUniformLocation(keep('stale-source-2', p2) && p2, 'uA') !== null && gl.getUniformLocation(p2, 'uB') === null, `${tag}: stale-source: after a status query`)
    // A program really made from B should be B's, not the one above. Where the driver itself hands out the one above
    // (see the top of this block) that is what the page gets either way: reported, not failed.
    const q = link(shader(VS, B), shader(FS, FLAT_FS)), dq = keep('fresh-b', q, () => gl.uniform1f(gl.getUniformLocation(q, 'uB') ?? gl.getUniformLocation(q, 'uA'), 1))
    const got = gl.getUniformLocation(q, 'uB') !== null ? 'B' : gl.getUniformLocation(q, 'uA') !== null ? 'A' : 'neither'
    check(dq.linked && got !== 'neither', `${tag}: fresh-b: linked "${uniformNames(dq)}"`)
    out.freshB = got
  }

  // One shader object in two programs; shaders deleted before the link; shaders detached and deleted after it.
  {
    const vs = shader(VS, flatVs('both', '0.2, 0.8, 0.3')), f1 = shader(FS, FLAT_FS), f2 = shader(FS, FLAT_FS.replace('vColor, 1.0', 'vColor.bgr, 1.0'))
    const p1 = attach(vs, f1), p2 = attach(vs, f2)
    gl.linkProgram(p1); gl.deleteShader(vs); gl.deleteShader(f2); gl.linkProgram(p2)
    keep('shared-1', p1, () => gl.uniform1f(gl.getUniformLocation(p1, 'both'), 1)); keep('shared-2', p2, () => gl.uniform1f(gl.getUniformLocation(p2, 'both'), 1))
    gl.detachShader(p1, f1); gl.deleteShader(f1)
    check(linked(p1) && gl.getAttachedShaders(p1).length === 1 && gl.getAttachedShaders(p2).length === 2, `${tag}: shared: attached shaders after detach`)
    const p3 = attach(shader(VS, flatVs('both', '0.2, 0.8, 0.3')), shader(FS, FLAT_FS)); gl.detachShader(p3, gl.getAttachedShaders(p3)[1]); gl.linkProgram(p3)
    check(linked(p3) === false, `${tag}: a program whose fragment shader was detached before the link linked`)
  }

  // Transform feedback (the cache leaves these to the driver).
  {
    const p = attach(shader(VS, `#version 300 es\nin vec4 p; out vec4 q; void main() { q = p * 2.0; gl_Position = p; }`), shader(FS, `#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(1.0); }`))
    gl.transformFeedbackVaryings(p, ['q'], gl.SEPARATE_ATTRIBS); gl.linkProgram(p); keep('feedback', p)
    check(gl.getProgramParameter(p, gl.TRANSFORM_FEEDBACK_VARYINGS) === 1 && gl.getTransformFeedbackVarying(p, 0).name === 'q', `${tag}: feedback: varyings`)
  }
  return out
}

// KHR_parallel_shader_compile: COMPLETION_STATUS is a boolean that becomes true, and the status is then there.
async function parallel(tag) {
  const ext = gl.getExtension('KHR_parallel_shader_compile'); if (!ext) return 'no KHR_parallel_shader_compile'
  const vs = shader(VS, flatVs('par', '0.5, 0.5, 0.5')), fs = shader(FS, FLAT_FS), p = link(vs, fs)
  const first = [gl.getShaderParameter(vs, ext.COMPLETION_STATUS_KHR), gl.getProgramParameter(p, ext.COMPLETION_STATUS_KHR)]
  check(first.every(v => typeof v === 'boolean'), `${tag}: parallel: COMPLETION_STATUS is ${JSON.stringify(first)}`)
  const until = performance.now() + 3000
  while (!gl.getProgramParameter(p, ext.COMPLETION_STATUS_KHR) && performance.now() < until) await new Promise(r => setTimeout(r, 5))
  check(gl.getProgramParameter(p, ext.COMPLETION_STATUS_KHR) === true && gl.getShaderParameter(vs, ext.COMPLETION_STATUS_KHR) === true && gl.getShaderParameter(fs, ext.COMPLETION_STATUS_KHR) === true, `${tag}: parallel: never complete`)
  check(linked(p) && gl.getShaderParameter(vs, gl.COMPILE_STATUS) === true, `${tag}: parallel: status after completion`)
  return `COMPLETION_STATUS first ${first.join('/')}`
}

const hash = (s) => { let h = 0x811c9dc5; for (let i = 0; i < s.length; i++) { h ^= s.charCodeAt(i); h = Math.imul(h, 0x01000193) } return (h >>> 0).toString(16).padStart(8, '0') }
const report = globalThis.report = { before: stats() }
let scene = build('first build')
report.firstBulkMs = scene.bulkMs; report.freshB = scene.freshB; report.afterFirst = stats(); report.parallel = await parallel('first build')
const first = JSON.stringify(scene.desc)
report.programs = Object.keys(scene.desc).length; report.reflection = scene.desc; report.reflectionHash = hash(first)

// With the cache active: once the first build's binaries are in the folder, the same programs again are loads.
const active = () => { const s = stats(); return !!(s && s.active) }
if (active()) {
  const until = performance.now() + 10000
  const settled = () => { const s = stats(); return s.written + s.dropped >= s.stored }
  while (!settled() && performance.now() < until) await new Promise(r => setTimeout(r, 20))
  check(settled(), `the folder has ${stats().written} of ${stats().stored} binaries after 10 s`)
  check(stats().dropped === 0, `${stats().dropped} binaries were not kept (the folder is full, or cannot be written)`)
  // Where the driver confuses texts it has met (see build), the three programs of that block get new texts and are
  // links again; everywhere else they are loads like the rest.
  const sane = scene.freshB === 'B'
  const s0 = stats(), again = build('second build', sane ? 0 : 4), s1 = stats()
  report.secondBulkMs = again.bulkMs; report.afterSecond = s1
  const loads = s1.hits - s0.hits, links = s1.misses - s0.misses
  // One link is left to the driver each time: the program whose broken shader nobody asked about has no binary to load.
  check(links === (sane ? 1 : 4) && loads > BULK, `second build: ${loads} programs loaded and ${links} linked from their shaders (all but ${sane ? 'the broken one' : 'the broken one and the three with new texts'} should be loads)`)
  check(s1.refused === s0.refused && s1.corrupt === s0.corrupt, `second build: refused ${s1.refused - s0.refused}, corrupt ${s1.corrupt - s0.corrupt}`)
  check(again.freshB === scene.freshB, `second build: the program of text B is ${again.freshB}'s, the first build's was ${scene.freshB}'s`)
  const second = JSON.stringify(again.desc)
  if (second !== first) for (const name in scene.desc) check(JSON.stringify(scene.desc[name]) === JSON.stringify(again.desc[name]), `${name}: a loaded program's reflection is not its linked one's: ${JSON.stringify(again.desc[name])} against ${JSON.stringify(scene.desc[name])}`)
  check(second === first, 'second build: the reflection differs')
  scene = again  // draw with the loaded programs
}
// Against the launch before (which may have linked what this one loaded, or the other way round).
{
  const key = `hello-program-cache:1:${gl.getParameter(gl.RENDERER)}:${gl.getParameter(gl.VERSION)}`, last = localStorage.getItem(key)
  report.lastLaunchHash = last
  check(last === null || last === report.reflectionHash, `the reflection (${report.reflectionHash}) is not the last launch's (${last})`)
  if (last === null) localStorage.setItem(key, report.reflectionHash)
}

// ---- the picture: one quad per program, the same in both eyes, nothing moving -----------------------------------
const quad = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, quad); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1]), gl.STATIC_DRAW)
const tex = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, tex)
gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2, 2, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([255, 64, 64, 255, 64, 255, 64, 255, 64, 64, 255, 255, 255, 255, 64, 255]))
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.REPEAT); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.REPEAT)
const COLS = 8, ROWS = Math.ceil(scene.draw.length / COLS)
for (const d of scene.draw) {
  d.vao = gl.createVertexArray(); gl.bindVertexArray(d.vao); gl.bindBuffer(gl.ARRAY_BUFFER, quad)
  const loc = gl.getAttribLocation(d.p, 'position'); gl.enableVertexAttribArray(loc); gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0)
  d.cell = gl.getUniformLocation(d.p, 'cell'); check(loc >= 0 && d.cell !== null, `${d.name}: no position or cell to draw with`)
}
gl.bindVertexArray(null)
const drawAll = () => {
  scene.draw.forEach((d, i) => {
    gl.useProgram(d.p); gl.bindVertexArray(d.vao); d.setup()
    gl.uniform4f(d.cell, -0.6 + 1.2 * ((i % COLS) + 0.5) / COLS, 0.5 - 1.0 * (Math.floor(i / COLS) + 0.5) / ROWS, 0.55 / COLS, 0.42 / ROWS)
    gl.drawArrays(gl.TRIANGLES, 0, 6)
  })
  gl.bindVertexArray(null)
}
const line = () => {
  const s = stats(), c = s ? `cache ${s.active ? 'active' : s.enabled ? 'asked for but off' : 'off'}: ${s.hits} loaded, ${s.misses} linked, ${s.bypassed} bypassed, ${s.refused} refused, ${s.corrupt} corrupt, ${s.written}/${s.stored} written, ${s.compiles} compiles (${s.compilesSkipped} skipped), shaders ${s.shaderMs.toFixed(1)} ms + links ${s.linkMs.toFixed(1)} ms` : 'no shaderCacheStats'
  return `hello-program-cache: ${report.programs} programs, reflection ${report.reflectionHash}; ${BULK} material-sized programs built in ${report.firstBulkMs.toFixed(1)} ms${report.secondBulkMs !== undefined ? `, again in ${report.secondBulkMs.toFixed(1)} ms` : ''}; ${report.parallel}; ${report.freshB === 'B' ? '' : `the driver gave text B the program of text ${report.freshB}; `}${c}`
}
const session = await navigator.xr.requestSession('immersive-vr')
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
const space = await session.requestReferenceSpace('local')
let frames = 0
session.requestAnimationFrame(function tick(t, frame) {
  session.requestAnimationFrame(tick)
  const layer = session.renderState.baseLayer, pose = frame.getViewerPose(space); if (!pose) return
  gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); gl.clearColor(0.02, 0.02, 0.03, 1); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
  gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, tex)
  for (const view of pose.views) { const vp = layer.getViewport(view); gl.viewport(vp.x, vp.y, vp.width, vp.height); drawAll() }
  if (++frames === 3) {
    const e = gl.getError(); check(e === gl.NO_ERROR, `GL error 0x${e.toString(16)} after the first frames`)
    report.final = stats(); report.fails = fails
    if (fails.length) { for (const f of fails) console.log('FAILED ' + f); console.log(`FAILED ${fails.length} checks; ${line()}`) } else console.log('READY ' + line())
  }
})
