// navigator.horizon — the Meta Platform SDK surface. Present only when the host bundled the SDK.
import { install as installDigitalGoods } from './digital-goods.js'
export function install(g) {
  const P = g.__native.platform
  const inviteWord = (w) => { const s = String(w ?? ''); if (!/^[A-Za-z0-9_.:-]{1,128}$/.test(s)) throw new TypeError('invites: not a short word'); return s }
  if (!P?.available) return
  const appId = g.__native.config?.app?.metaAppId
  const ready = appId ? P.init(String(appId)).then(() => true, (e) => { g.__native.log(3, `horizon init failed: ${e?.message ?? e}`); return false }) : Promise.resolve(false)
  const after = (f) => ready.then(ok => ok ? f() : Promise.reject(new Error('horizon not initialised')))
  // The platform client core's status → the code Meta's SDKs hand an app (core-kotlin 0.2.2: MessageUtils,
  // HzAPIStatusCode.fromStatusCode; the enum a module's SDK publishes, RateAndReviewStatusCode): 0 success, 1 internal
  // error, 2 not initialised, 3 not entitled, 4 rate limit, 5 forbidden, 6 no network, and a provider's own code
  // (1001 unknown, 1002 feature not enabled, 1003 not supported, 1004 initialisation failed, 1005 Graph API error),
  // which comes as status 10 with the code in the message. An error's message is JSON: { error: { code, message } },
  // also inside the text of the exception a refused connection throws (then with the core's status as its code).
  const CORE_STATUS = { 0: 0, 2: 2, 11: 3, 9: 4, 15: 5, 18: 6 }
  const platformError = (text) => { try { const e = JSON.parse(text.slice(text.indexOf('{')))?.error; return e && typeof e === 'object' ? e : null } catch { return null } }
  const reviewAnswer = (status, text) => {
    const error = status === 0 ? null : platformError(String(text ?? ''))
    const code = status === 10 && Number.isInteger(error?.code) ? error.code : CORE_STATUS[status] ?? 1
    return { ok: code === 0, code, message: typeof error?.message === 'string' ? error.message : String(text ?? '') }
  }
  const horizon = Object.freeze({
    ready,
    // A failed init counts as a failed check (Meta's rule), so entitled() is false rather than rejected.
    entitled: () => after(() => P.entitled()).catch(() => false),
    // Never rejects: with no answer the game has to fall back to what it knows (its cache, else the strictest reading).
    ageCategory: () => after(() => P.ageCategory()).catch(() => 'unknown'),
    user: () => after(() => P.user()),
    ...(typeof P.userProof === 'function' ? { userProof: () => after(() => P.userProof()) } : {}),
    leaderboards: Object.freeze({
      write: (name, score, opts = {}) => after(() => P.lbWrite(String(name), Math.round(score), opts.extra ?? '', !!opts.force)),
      read: (name, opts = {}) => after(() => P.lbRead(String(name), opts.limit ?? 10, opts.filter ?? 'none', opts.startAt ?? 'top')),
    }),
    // Add-ons (durables and consumables). products(skus) -> [{ sku, name, description, type, formattedPrice, currency,
    // amountInHundredths }]; purchases() -> what the viewer owns: [{ sku, purchaseId, type, grantTime, expirationTime,
    // developerPayload }]; purchase(sku) opens the store's checkout and resolves with the purchase (rejects when the
    // person backs out); consume(sku) uses up a consumable. The same through the Digital Goods API: digital-goods.js.
    iap: Object.freeze({
      products: (skus) => after(() => P.iapProducts(Array.from(skus || [], String))),
      purchases: () => after(() => P.iapPurchases()),
      purchase: (sku) => after(() => P.iapCheckout(String(sku))),
      consume: (sku) => after(() => P.iapConsume(String(sku))),
    }),
    ...(typeof P.invitePresence === 'function' && typeof P.invitePanel === 'function' && typeof P.inviteClear === 'function' && typeof P.inviteArrival === 'function' ? {
      invites: Object.freeze({
        presence: (destination, lobby) => { let d, l; try { d = inviteWord(destination); l = inviteWord(lobby) } catch (e) { return Promise.reject(e) } return after(() => P.invitePresence(d, l)) },
        panel: () => after(() => P.invitePanel()),
        clear: () => after(() => P.inviteClear()),
        arrival: () => after(() => P.inviteArrival()).catch(() => null),
      }),
    } : {}),
    // Meta's Rate and Review (host.json platform.rateAndReview): asks the store for its own rating dialog, over the
    // game. Resolves { ok, code, message } and never rejects. ok: the store TOOK the request, which is all it tells an
    // app; whether the dialog shows is the store's decision (not within 90 days of the last one, enough play time, a
    // bought copy from the Production channel...). code: the status as Meta's SDKs give it (reviewAnswer), -1 where
    // there was nothing to ask. The request is Horizon OS's platform client core's, not the C API's the natives above
    // call (host/platform/horizon_core.cpp), and the one request of its kind a page can make: the native takes no
    // argument. Connected at the first call, so a game that never asks pays nothing at launch.
    ...(typeof P.rateAndReview === 'function' ? {
      rateAndReview: () => new Promise((yes) => yes(P.rateAndReview())).then(
        (a) => reviewAnswer(Number(a?.code), a?.message),
        (e) => { const text = String(e?.message ?? e), refusal = platformError(text); return Number.isInteger(refusal?.code) ? reviewAnswer(refusal.code, text) : { ok: false, code: -1, message: text } }),
    } : {}),
    achievements: Object.freeze({ unlock: (k) => after(() => P.achUnlock(String(k))), add: (k, n = 1) => after(() => P.achAdd(String(k), n)), bits: (k, b) => after(() => P.achBits(String(k), String(b))), all: () => after(() => P.achAll()) }),
  })
  Object.defineProperty(g.navigator, 'horizon', { value: horizon, enumerable: true, configurable: false })
  // A host built before the purchase natives has none: the page's `'getDigitalGoodsService' in window` then says so.
  if (typeof P.iapProducts === 'function') installDigitalGoods(g, horizon.iap)
}
