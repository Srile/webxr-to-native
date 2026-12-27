// navigator.horizon in a build with app.metaAppId, and its rateAndReview() (host.json platform.rateAndReview) through
// Horizon OS's platform client core. The app id in host.json is a placeholder, not an app in Meta's dashboard: the
// Platform SDK starts and finds nobody entitled to it, and the platform service refuses the client core its
// connection for the same reason (code 3). That refusal is still the platform's own answer, and it only comes when
// the whole way there works (the manifest's supplement, its classes loaded into this app without Java, the call over
// JNI, the service), so READY is any answer of the platform's: every code but -1, which is the host's own "there was
// nothing to ask". With an app id the headset's account is entitled to (in a copy of host.json) the answer is the
// store's, to the request itself. Whether the dialog shows needs the store's build of a real app and a person in the
// headset.
const out = (globalThis.__helloHorizon = { done: false })
const log = (s) => console.log(`[hello-horizon] ${s}`)
const within = (p, ms, what) => Promise.race([p, new Promise((_, no) => setTimeout(() => no(new Error(`${what}: nothing in ${ms / 1000} s`)), ms))])
try {
  const h = navigator.horizon
  if (!h) throw new Error('navigator.horizon is absent (a build without app.metaAppId, or not a Quest)')
  out.init = await within(h.ready, 20000, 'horizon.ready'); log(`Platform SDK init: ${out.init}`)
  out.entitled = await within(h.entitled(), 20000, 'entitled()'); log(`entitled: ${out.entitled}`)
  if (typeof h.rateAndReview !== 'function') throw new Error('navigator.horizon.rateAndReview is absent (host.json platform.rateAndReview is not set)')
  const t0 = performance.now()
  out.review = await within(h.rateAndReview(), 90000, 'rateAndReview()')
  log(`rateAndReview() after ${Math.round(performance.now() - t0)} ms: ${JSON.stringify(out.review)}`)
  if (out.review.code === -1) throw new Error(`the client core had nothing to ask or did not answer: ${out.review.message}`)
  log(`READY the platform answered rateAndReview() with code ${out.review.code}${out.review.ok ? ' (the store took the request)' : `: ${out.review.message}`}`)
} catch (e) { out.error = String(e?.message ?? e); log(`FAILED ${out.error}`) }
out.done = true
