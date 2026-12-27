// navigator.horizon — the Meta Platform SDK surface. Present only when the host bundled the SDK.
import { install as installDigitalGoods } from './digital-goods.js'
export function install(g) {
  const P = g.__native.platform
  const inviteWord = (w) => { const s = String(w ?? ''); if (!/^[A-Za-z0-9_.:-]{1,128}$/.test(s)) throw new TypeError('invites: not a short word'); return s }
  if (!P?.available) return
  const appId = g.__native.config?.app?.metaAppId
  const ready = appId ? P.init(String(appId)).then(() => true, (e) => { g.__native.log(3, `horizon init failed: ${e?.message ?? e}`); return false }) : Promise.resolve(false)
  const after = (f) => ready.then(ok => ok ? f() : Promise.reject(new Error('horizon not initialised')))
  // The requests Meta ships in its Unity and Android (Kotlin) SDKs only, not in the C API the natives above call: they
  // go to Horizon OS's own platform client core (host/platform/horizon_core.cpp), as those two SDKs' do. Connected at
  // the first such request, so a game that makes none pays nothing at launch. A host built before these natives, and
  // a Horizon OS without the core, have none to ask.
  let core
  const coreReady = () => core ??= (appId && typeof P.coreInit === 'function' && typeof P.coreRequest === 'function'
    ? P.coreInit(String(appId)).then(() => true, (e) => { g.__native.log(3, `horizon platform client core: ${e?.message ?? e}`); return false })
    : Promise.resolve(false))
  const coreRequest = (module, request, data = {}, apiVersion = 1) => coreReady().then(ok => ok ? P.coreRequest(module, request, apiVersion, JSON.stringify(data)) : Promise.reject(new Error('no platform client core')))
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
    // Meta's Rate and Review: asks the store for its own rating dialog, over the game. Resolves { ok, code, message }
    // and never rejects. ok: the store TOOK the request, which is all it tells an app; whether the dialog shows is
    // the store's decision (not within 90 days of the last one, enough play time, a bought copy from the Production
    // channel...). code: the platform's status (0; 1002 "not this time"), -1 where there was no client core to ask.
    rateAndReview: () => coreRequest('rate_and_review', 'rate_and_review_launcher').then(
      (a) => ({ ok: a?.code === 0, code: Number(a?.code), message: String(a?.message ?? '') }),
      (e) => ({ ok: false, code: -1, message: String(e?.message ?? e) })),
    achievements: Object.freeze({ unlock: (k) => after(() => P.achUnlock(String(k))), add: (k, n = 1) => after(() => P.achAdd(String(k), n)), bits: (k, b) => after(() => P.achBits(String(k), String(b))), all: () => after(() => P.achAll()) }),
  })
  Object.defineProperty(g.navigator, 'horizon', { value: horizon, enumerable: true, configurable: false })
  // A host built before the purchase natives has none: the page's `'getDigitalGoodsService' in window` then says so.
  if (typeof P.iapProducts === 'function') installDigitalGoods(g, horizon.iap)
}
