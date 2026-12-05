// Copper Download Manager - extension background (Chrome & Firefox MV3).
//
// Goal: beat the browser. Cancel downloads synchronously on creation, cache
// everything aggressively, intercept link clicks in content scripts before the
// browser handles them, and fail gracefully back to the browser if Copper is
// unreachable. The extension forwards page context (cookies, Referer, UA) for
// authenticated downloads and accepts blob:/data: uploads from content scripts.
"use strict";

const STORAGE_KEY = "copperExtensionEnabled";
const SETTINGS_KEY = "copperSettings";
const LAST_RESULT_KEY = "copperLastResult";
const STATUS_PAGE = "copper.html";
const HTTP_API = "http://127.0.0.1:24680";
const HTTP_TIMEOUT = 2000;
const BLOB_TIMEOUT = 60000;
const REGISTER_TIMEOUT = 60000;
const LAUNCH_RETRY_MS = 1000;
const MAX_COOKIES = 40;
const MAX_COOKIE_VALUE = 512;
const MAX_COOKIE_BYTES = 8192;
const MAX_HEADERS = 20;
const MAX_HEADER_VALUE = 512;
const MAX_BLOB_BYTES = 25 * 1024 * 1024;
const MAX_BLOB_BASE64 = Math.ceil(MAX_BLOB_BYTES / 3) * 4 + 1024;

const api = typeof browser !== "undefined" && browser.runtime ? browser : chrome;

function msg(key, subs) {
  try {
    return api.i18n.getMessage(key, subs) || key;
  } catch (e) {
    return key;
  }
}

const DEFAULT_SETTINGS = {
  autoCapture: true,
  showBar: true,
  contextMenus: true,
  notifyOnFail: true,
  captureEveryLink: false,
  forwardingCookies: true,
  forwardingHeaders: true,
  blobCapture: true,
  dedupeWindowMs: 8000,
  maxBatch: 12,
  defaultFormat: "mp4",
  fallbackToBrowserOnFailure: true
};

let settings = { ...DEFAULT_SETTINGS };
let settingsLoaded = false;
let settingsLoadPromise = null;

function loadSettings() {
  if (settingsLoaded) return Promise.resolve(settings);
  if (settingsLoadPromise) return settingsLoadPromise;
  settingsLoadPromise = new Promise((resolve) => {
    api.storage.local.get([SETTINGS_KEY], (items) => {
      const saved = items[SETTINGS_KEY] || {};
      settings = { ...DEFAULT_SETTINGS, ...saved };
      settingsLoaded = true;
      settingsLoadPromise = null;
      resolve(settings);
    });
  });
  return settingsLoadPromise;
}

function saveSettings(next) {
  settings = { ...settings, ...next };
  api.storage.local.set({ [SETTINGS_KEY]: settings });
}

function getCurrentEnabledState() {
  return new Promise((resolve) => {
    api.storage.local.get([STORAGE_KEY], (items) => {
      resolve(items[STORAGE_KEY] !== false);
    });
  });
}

function setCurrentEnabledState(enabled) {
  api.storage.local.set({ [STORAGE_KEY]: enabled });
}

function rememberResult(ok, detail) {
  api.storage.local.set({ [LAST_RESULT_KEY]: { ok, detail, at: Date.now() } });
}

// Auth
const NATIVE_HOST = "com.copper.dm";
let apiToken = "";
let apiTokenLoaded = false;
let tokenFetch = null;
let registrationDeniedUntil = 0;

function nativeGetToken() {
  return new Promise((resolve) => {
    try {
      api.runtime.sendNativeMessage(NATIVE_HOST, { action: "getToken" }, (reply) => {
        void api.runtime.lastError;
        resolve(reply && reply.ok && reply.token ? String(reply.token) : "");
      });
    } catch (e) {
      resolve("");
    }
  });
}

function httpApiOnce(path, method, body, token, timeoutMs) {
  return new Promise((resolve) => {
    let timer;
    const controller = new AbortController();
    const opts = {
      method: method || "GET",
      cache: "no-store",
      signal: controller.signal,
      headers: {}
    };
    if (body) {
      opts.headers["Content-Type"] = "application/json";
      opts.body = JSON.stringify(body);
    }
    if (token) opts.headers["X-Copper-Token"] = token;
    fetch(`${HTTP_API}${path}`, opts)
      .then(async (res) => {
        let j = null;
        try {
          j = await res.json();
        } catch (e) {}
        resolve({ ok: res.ok, status: res.status, json: j });
      })
      .catch((e) => {
        resolve({ ok: false, status: 0, json: null, error: e.message });
      })
      .finally(() => clearTimeout(timer));
    timer = setTimeout(() => controller.abort(), timeoutMs || HTTP_TIMEOUT);
  });
}

function registerWithApp() {
  if (Date.now() < registrationDeniedUntil) return Promise.resolve("");
  return httpApiOnce("/api/register", "POST", { extensionId: api.runtime.id }, "", REGISTER_TIMEOUT).then((res) => {
    if (res.ok && res.json && res.json.token) return String(res.json.token);
    if (res.status === 403) registrationDeniedUntil = Date.now() + 60000;
    return "";
  });
}

function fetchApiToken() {
  return nativeGetToken().then((t) => (t ? t : registerWithApp()));
}

function ensureApiToken() {
  if (apiTokenLoaded) return Promise.resolve(apiToken);
  if (!tokenFetch) {
    tokenFetch = fetchApiToken().then((t) => {
      tokenFetch = null;
      if (t) {
        apiToken = t;
        apiTokenLoaded = true;
      }
      return t;
    });
  }
  return tokenFetch;
}

function refreshApiToken() {
  apiToken = "";
  apiTokenLoaded = false;
  return ensureApiToken();
}

function httpApi(path, method, body, timeoutMs) {
  return ensureApiToken().then((token) =>
    httpApiOnce(path, method, body, token, timeoutMs).then((res) => {
      if (res.status !== 401) return res;
      return refreshApiToken().then((t) => httpApiOnce(path, method, body, t, timeoutMs));
    })
  );
}

async function httpPing() {
  const res = await httpApi("/api/ping", "GET");
  return res.status >= 200 && res.status < 500;
}

function launchCopper() {
  try {
    api.tabs.create({ url: "copper://open" });
  } catch (e) {}
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

async function postWithLaunch(path, body, timeoutMs) {
  let res = await httpApi(path, "POST", body, timeoutMs);
  let definitive = res.status >= 400 && res.status <= 499;
  let retried = false;
  if (!res.ok && !definitive) {
    launchCopper();
    await sleep(LAUNCH_RETRY_MS);
    res = await httpApi(path, "POST", body, timeoutMs);
    definitive = res.status >= 400 && res.status <= 499;
    retried = true;
  }
  return { res, definitive, retried };
}

// Page context / auth forwarding
function cleanString(value, max) {
  return typeof value === "string" ? value.slice(0, max || 2048) : "";
}

function cleanUserAgent(value) {
  const s = cleanString(value, 512);
  if (!s || /[\r\n\0]/.test(s)) return "";
  // The app enforces a 512-byte cap; a multi-byte UA could otherwise pass the
  // character limit here and still be rejected on the wire.
  try {
    if (new TextEncoder().encode(s).length > 512) return "";
  } catch (e) {}
  return s;
}

// downloads.onCreated does not expose the tab's UA, so fall back to the
// browser's own UA. Sending a real value avoids the app rejecting an empty
// userAgent while still keeping the field optional on the wire.
function backgroundUserAgent() {
  try {
    return cleanUserAgent(navigator.userAgent);
  } catch (e) {
    return "";
  }
}

function validPageUrl(value) {
  const s = cleanString(value, 2048);
  return /^https?:\/\//i.test(s) ? s : "";
}

function sanitizeHeaders(raw) {
  const out = {};
  if (!raw || typeof raw !== "object" || Array.isArray(raw)) return out;
  // Hop-by-hop and browser-controlled headers are never forwarded. Cookies
  // come from the cookie store; Authorization is allowed so token-protected
  // downloads supplied by a page can still be authenticated.
  const blocked = new Set(("accept-charset accept-encoding connection content-length " +
    "content-type cookie cookie2 date dnt expect host keep-alive origin proxy-authenticate " +
    "proxy-authorization proxy-connection referer set-cookie te trailer transfer-encoding " +
    "upgrade via x-copper-token").split(/\s+/));
  let count = 0;
  for (const key of Object.keys(raw)) {
    if (count >= MAX_HEADERS) break;
    const name = String(key);
    if (!/^[A-Za-z0-9-]{1,64}$/.test(name) || blocked.has(name.toLowerCase())) continue;
    const value = raw[key];
    if (typeof value !== "string" && typeof value !== "number") continue;
    const str = String(value);
    if (!str || str.length > MAX_HEADER_VALUE) continue;
    out[name] = str;
    count += 1;
  }
  return out;
}

// cookies.getAll({url}) only returns cookies the browser lets this extension
// see for that URL; same-site restrictions are enforced by the browser itself.
function cookiesForUrl(url) {
  if (!/^https?:\/\//i.test(String(url || ""))) return Promise.resolve({});
  return new Promise((resolve) => {
    const finish = (list) => {
      void api.runtime.lastError;
      const out = {};
      let total = 0;
      if (Array.isArray(list)) {
        for (const c of list) {
          if (Object.keys(out).length >= MAX_COOKIES) break;
          const name = c && c.name;
          if (typeof name !== "string" || !name) continue;
          const value = typeof c.value === "string" ? c.value : "";
          if (!value || value.length > MAX_COOKIE_VALUE) continue;
          if (total + name.length + value.length > MAX_COOKIE_BYTES) break;
          out[name] = value;
          total += name.length + value.length;
        }
      }
      resolve(out);
    };
    try {
      const pending = api.cookies.getAll({ url }, finish);
      if (pending && typeof pending.then === "function") pending.then(finish, () => resolve({}));
    } catch (e) {
      // Firefox's promise API rejects a callback argument; retry without one.
      try {
        api.cookies.getAll({ url }).then(finish, () => resolve({}));
      } catch (e2) {
        resolve({});
      }
    }
  });
}

function makeTask(url, opts = {}) {
  const o = opts || {};
  return {
    url: cleanString(url, 4096),
    filename: cleanString(o.filename || "", 512),
    path: cleanString(o.path || "", 1024),
    format: typeof o.format === "string" ? cleanString(o.format, 64) : settings.defaultFormat,
    pageUrl: validPageUrl(o.pageUrl),
    referrer: validPageUrl(o.referrer || o.pageUrl),
    userAgent: cleanUserAgent(o.userAgent) || backgroundUserAgent(),
    headers: sanitizeHeaders(o.headers),
    bypassFilter: !!o.bypassFilter,
    captureCheck: true
  };
}

async function contextFor(payload = {}, tab = null, sender = null) {
  await loadSettings();
  const p = payload && typeof payload === "object" ? payload : {};
  const senderTab = tab || p.tab || (sender && sender.tab) || null;
  const pageUrl = validPageUrl(p.pageUrl) || validPageUrl(senderTab && senderTab.url) ||
    validPageUrl(sender && sender.url);
  return {
    pageUrl,
    referrer: validPageUrl(p.referrer) || pageUrl,
    userAgent: cleanUserAgent(p.userAgent) || backgroundUserAgent(),
    headers: sanitizeHeaders(p.headers),
    tabId: senderTab && senderTab.id
  };
}

function getTab(tabId) {
  return new Promise((resolve) => {
    if (tabId == null || !api.tabs) return resolve(null);
    try {
      const pending = api.tabs.get(tabId, (tab) => {
        void api.runtime.lastError;
        resolve(tab || null);
      });
      if (pending && typeof pending.then === "function") pending.then(resolve, () => resolve(null));
    } catch (e) {
      try {
        api.tabs.get(tabId).then(resolve, () => resolve(null));
      } catch (e2) {
        resolve(null);
      }
    }
  });
}

// Dedupe by URL + page context so the same file linked from two pages is kept.
const recent = new Map();
const inFlight = new Set();
const browserFallbacks = new Map();
let queue = [];
let queueBusy = false;

function taskKey(task) {
  return `${task.url}\u0000${task.pageUrl || ""}`;
}

function isDup(task) {
  const key = taskKey(task);
  if (inFlight.has(key)) return { dup: true, record: recent.get(key) };
  const record = recent.get(key);
  if (record && Date.now() - record.at < settings.dedupeWindowMs) {
    return { dup: true, record };
  }
  recent.set(key, { at: Date.now(), accepted: null });
  if (recent.size > 500) recent.delete(recent.keys().next().value);
  return { dup: false, record: null };
}

function enqueue(task) {
  queue.push(task);
  drainQueue();
}

async function drainQueue() {
  if (queueBusy) return;
  queueBusy = true;
  while (queue.length > 0) {
    const task = queue.shift();
    const key = task.key || taskKey(task);
    inFlight.add(key);
    try {
      const result = await sendToCopper(task);
      if (recent.has(key)) recent.set(key, { at: Date.now(), accepted: result.accepted });
      if (task.resolve) task.resolve(result);
      if (task.onResult) task.onResult(result);
    } finally {
      inFlight.delete(key);
    }
    await sleep(100);
  }
  queueBusy = false;
}

// Send
async function sendToCopper(task, filename = "", path = "", format) {
  await loadSettings();
  const t = (task && typeof task === "object")
    ? makeTask(task.url, task)
    : makeTask(task, { filename, path, format: format || settings.defaultFormat });
  if (!t.url) return { accepted: false, reason: "invalid" };
  const enabled = await getCurrentEnabledState();
  if (!enabled) return { accepted: false, reason: "disabled" };

  const forwardAuth = settings.forwardingCookies !== false && settings.forwardingHeaders !== false;
  const body = {
    url: t.url,
    filename: t.filename,
    path: t.path,
    format: t.format,
    pageUrl: t.pageUrl,
    cookies: forwardAuth ? await cookiesForUrl(t.url) : {},
    headers: forwardAuth ? t.headers : {},
    bypassFilter: t.bypassFilter,
    captureCheck: t.captureCheck
  };
  // Optional context fields are omitted when absent. A normal browser download
  // may have no page URL, and older app builds rejected an empty userAgent.
  const referer = t.referrer || t.pageUrl;
  if (referer) body.referer = referer;
  if (t.userAgent) body.userAgent = t.userAgent;

  const sent = await postWithLaunch("/api/download", body);
  if (sent.res.ok) {
    rememberResult(true, sent.retried ? "http-after-launch" : "http");
    return { accepted: true, reason: sent.retried ? "http-after-launch" : "http" };
  }
  const detail = sent.res.json && sent.res.json.error ? String(sent.res.json.error) : "";
  rememberResult(false, sent.definitive ? "rejected" : "unreachable");
  return {
    accepted: false,
    reason: "failed",
    detail,
    notInstalled: !sent.definitive
  };
}

// In-page blob:/data: payloads are uploaded to the app's blob endpoint.
async function sendBlob(task) {
  await loadSettings();
  const url = cleanString(task && task.url, 4096);
  if (!/^(blob|data):/i.test(url)) return { accepted: false, reason: "invalid" };
  const data = typeof task.data === "string" ? task.data : "";
  if (!data || data.length > MAX_BLOB_BASE64) {
    return { accepted: false, reason: "too-large" };
  }
  const enabled = await getCurrentEnabledState();
  if (!enabled) return { accepted: false, reason: "disabled" };
  const body = {
    url,
    filename: cleanString(task.filename || "", 512),
    path: "",
    data,
    pageUrl: validPageUrl(task.pageUrl),
    captureCheck: true
  };
  const referer = validPageUrl(task.referrer || task.pageUrl);
  if (referer) body.referer = referer;
  const userAgent = cleanUserAgent(task.userAgent) || backgroundUserAgent();
  if (userAgent) body.userAgent = userAgent;
  const res = await httpApi("/api/blob", "POST", body, BLOB_TIMEOUT);
  if (res.ok) {
    rememberResult(true, "blob");
    return { accepted: true, reason: "blob" };
  }
  if (res.status === 0) launchCopper();
  const detail = res.json && res.json.error ? String(res.json.error) : "";
  rememberResult(false, "blob-failed");
  return { accepted: false, reason: "failed", detail };
}

function dispatchWithResult(task) {
  const t = makeTask(task && task.url, task || {});
  if (!t.url) return Promise.resolve({ accepted: false, reason: "invalid" });
  const check = isDup(t);
  if (check.dup) {
    return Promise.resolve(check.record && check.record.accepted === false
      ? { accepted: false, reason: "previous-failure" }
      : { accepted: true, reason: "duplicate" });
  }
  return new Promise((resolve) => enqueue({ ...t, key: taskKey(t), resolve }));
}

function dispatch(url, filename = "", path = "", format = "", context = null, bypassFilter = false) {
  const ctx = context || {};
  return dispatchWithResult(makeTask(url, {
    filename,
    path,
    format: format || settings.defaultFormat,
    ...ctx,
    bypassFilter: bypassFilter || !!ctx.bypassFilter
  })).then((r) => r.accepted);
}

function dispatchBatch(urls, filenamePrefix = "", format = settings.defaultFormat, context = null) {
  const unique = [];
  for (const u of urls || []) {
    const task = makeTask(u, {
      filename: filenamePrefix ? `${filenamePrefix}-${unique.length + 1}` : "",
      format,
      ...(context || {})
    });
    if (!task.url || unique.some((t) => t.url === task.url)) continue;
    if (isDup(task).dup) continue;
    unique.push(task);
  }
  const take = unique.slice(0, settings.maxBatch);
  for (const task of take) enqueue({ ...task, key: taskKey(task) });
  rememberResult(true, "batch");
  return Promise.resolve({ accepted: true, count: take.length });
}

function notifyDispatchFailed(result) {
  const title = msg("notifyTitle");
  let message = msg("notifyUnreachable");
  if (result && result.detail) {
    message = msg("notifyRejected", [result.detail]);
  }
  try {
    api.notifications.create({
      type: "basic",
      iconUrl: api.runtime.getURL("icons/icon128.png"),
      title,
      message,
    });
  } catch (e) {}
}

function openStatusTab(notInstalled) {
  let url = api.runtime.getURL(STATUS_PAGE);
  if (notInstalled) url += "?status=not-installed";
  api.tabs.create({ url });
}

// Filters
function normalizeExt(ext) {
  return (ext || "").toLowerCase().replace(/^\.+/, "");
}

function extOfUrlOrName(url, name) {
  const src = (name || "").split(/[\\/]/).pop() || url || "";
  const m = src.match(/\.([a-z0-9]+)(?:$|[?#])/i);
  return m ? normalizeExt(m[1]) : "";
}

const FILTER_CACHE_TTL = 30000;
let filterCache = { ts: 0, data: null };

const DEFAULT_EXCLUDE = "png jpg jpeg gif webp bmp svg ico avif jfif heic heif tif tiff raw psd eps ai dng cr2 nef arw exr".split(/\s+/);
const DEFAULT_INCLUDE = "".split(/\s+/).filter(Boolean);

async function fetchFilterConfig() {
  const now = Date.now();
  if (filterCache.data && now - filterCache.ts < FILTER_CACHE_TTL) return filterCache.data;
  const res = await httpApi("/api/download-filters", "GET");
  if (res.ok && res.json) {
    const j = res.json;
    const cfg = {
      enabled: j.enabled !== false,
      include: (j.include || []).map(normalizeExt).filter(Boolean),
      exclude: (j.exclude || []).map(normalizeExt).filter(Boolean),
    };
    filterCache = { ts: now, data: cfg };
    return cfg;
  }
  return filterCache.data || { enabled: true, include: DEFAULT_INCLUDE.slice(), exclude: DEFAULT_EXCLUDE.slice() };
}

function shouldCaptureExtension(ext, cfg) {
  if (!cfg.enabled) return true;
  const e = normalizeExt(ext);
  if (!e) return true;
  if (cfg.exclude.includes(e)) return false;
  if (cfg.include.length > 0 && !cfg.include.includes(e)) return false;
  return true;
}

// A fallback re-download triggers onCreated again; let that one through so the
// browser keeps the file instead of cancelling it in a loop.
function redownloadInBrowser(item) {
  if (!item || !item.url) return;
  browserFallbacks.set(item.url, Date.now());
  try {
    api.downloads.download({ url: item.url, filename: item.filename, saveAs: false });
  } catch (e) {}
}

function failedCapture(item, result) {
  if (settings.fallbackToBrowserOnFailure) redownloadInBrowser(item);
  if (settings.notifyOnFail) notifyDispatchFailed(result);
}

// Auto-capture - cancel immediately, synchronously if possible
api.downloads.onCreated.addListener((item) => {
  if (!item || !item.url) return;
  // blob:/data: downloads are uploaded by the content script instead.
  if (/^(blob|data):/i.test(item.url)) return;

  const fallback = browserFallbacks.get(item.url);
  if (fallback && Date.now() - fallback < 10000) {
    browserFallbacks.delete(item.url);
    return;
  }

  // Cancel first, then decide - this is the key to beating the browser.
  try {
    api.downloads.cancel(item.id);
  } catch (e) {}

  (async () => {
    const enabled = await getCurrentEnabledState();
    await loadSettings();
    if (!enabled || !settings.autoCapture) {
      if (settings.fallbackToBrowserOnFailure) redownloadInBrowser(item);
      return;
    }

    const ext = extOfUrlOrName(item.url, item.filename || "");
    const cfg = await fetchFilterConfig();
    if (!shouldCaptureExtension(ext, cfg)) {
      // Filtered out - let the browser handle it.
      if (settings.fallbackToBrowserOnFailure) redownloadInBrowser(item);
      return;
    }

    let tab = null;
    if (item.tabId != null) tab = await getTab(item.tabId);
    const ctx = await contextFor({ pageUrl: tab && tab.url || "" }, tab);
    const result = await dispatchWithResult(makeTask(item.url, {
      ...ctx,
      filename: (item.filename || "").split(/[\\/]/).pop() || "",
      path: "",
      format: ""
    }));
    if (result.accepted) {
      rememberResult(true, "intercepted");
    } else {
      // Copper refused, is disabled or cannot be reached: restore the browser
      // download regardless of why it failed.
      failedCapture(item, result);
    }
  })().catch(() => {});
});

// Context menus
const MENU_DEFS = [
  { id: "copper-link", title: msg("menuLink"), contexts: ["link"] },
  { id: "copper-image", title: msg("menuImage"), contexts: ["image"] },
  { id: "copper-video", title: msg("menuVideo"), contexts: ["video"] },
  { id: "copper-audio", title: msg("menuAudio"), contexts: ["audio"] },
  { id: "copper-selection-video", title: msg("menuSelectionMp4"), contexts: ["selection"] },
  { id: "copper-selection-mp3", title: msg("menuSelectionMp3"), contexts: ["selection"] },
  { id: "copper-page-media", title: msg("menuPageMedia"), contexts: ["page"] },
  { id: "copper-magnet", title: msg("menuMagnet"), contexts: ["link"] },
  { id: "copper-playlist-mp4", title: msg("menuPlaylistMp4"), contexts: ["page", "link"] },
  { id: "copper-playlist-mp3", title: msg("menuPlaylistMp3"), contexts: ["page", "link"] },
];

let menusBuildChain = Promise.resolve();

function removeAllMenus() {
  return new Promise((resolve) => {
    try {
      api.contextMenus.removeAll(() => {
        void api.runtime.lastError;
        resolve();
      });
    } catch (e) {
      resolve();
    }
  });
}

function buildMenus() {
  const run = () => removeAllMenus().then(() => {
    for (const def of MENU_DEFS) {
      try {
        api.contextMenus.create(def, () => void api.runtime.lastError);
      } catch (e) {}
    }
  });
  menusBuildChain = menusBuildChain.then(run, run);
  return menusBuildChain;
}

api.runtime.onInstalled.addListener(() => {
  api.storage.local.get([STORAGE_KEY], (items) => {
    if (items[STORAGE_KEY] === undefined) {
      api.storage.local.set({ [STORAGE_KEY]: true });
    }
  });
  loadSettings().then(() => {
    if (settings.contextMenus) buildMenus();
  });
});

api.contextMenus.onClicked.addListener((info, tab) => {
  loadSettings().then(async () => {
    const ctx = { ...(await contextFor({ pageUrl: info.pageUrl || "" }, tab)), bypassFilter: true };
    const filenameOf = (src) => (src || "").split("/").pop().split("?")[0].split("#")[0] || "download";

    if (info.menuItemId === "copper-link" && info.linkUrl) {
      dispatch(info.linkUrl, filenameOf(info.linkUrl), "", "", ctx);
      return;
    }
    if ((info.menuItemId === "copper-image" || info.menuItemId === "copper-video" ||
         info.menuItemId === "copper-audio") && info.srcUrl) {
      dispatch(info.srcUrl, filenameOf(info.srcUrl), "", "", ctx);
      return;
    }
    if (info.menuItemId === "copper-selection-video" && info.selectionText) {
      const text = info.selectionText.trim();
      if (/^(https?|ftp):/i.test(text)) {
        dispatch(text, filenameOf(text), "", "mp4", ctx);
      }
      return;
    }
    if (info.menuItemId === "copper-selection-mp3" && info.selectionText) {
      const text = info.selectionText.trim();
      if (/^(https?|ftp):/i.test(text)) {
        dispatch(text, filenameOf(text), "", "mp3", ctx);
      }
      return;
    }
    if (info.menuItemId === "copper-magnet" && info.linkUrl && info.linkUrl.startsWith("magnet:")) {
      dispatch(info.linkUrl, "", "", "", ctx);
      return;
    }
    if (info.menuItemId === "copper-page-media") {
      collectPageMedia(info.tabId ? { tabId: info.tabId } : {}).then((list) => {
        if (list && list.length > 0) {
          dispatchBatch(list, "page-media", settings.defaultFormat, ctx);
        } else {
          notifyDispatchFailed({ detail: msg("detailNoMedia") });
        }
      });
      return;
    }
    if (info.menuItemId === "copper-playlist-mp4" || info.menuItemId === "copper-playlist-mp3") {
      const url = info.linkUrl || info.pageUrl;
      if (url) {
        dispatch(url, msg("fallbackFullPlaylist"), "", info.menuItemId === "copper-playlist-mp3" ? "playlist-mp3" : "playlist-mp4", ctx);
      }
      return;
    }
  });
});

function collectPageMedia(opts) {
  return new Promise((resolve) => {
    const sendTo = (tabId) => {
      try {
        api.tabs.sendMessage(tabId, { action: "collectMedia" }, (resp) => {
          void api.runtime.lastError;
          if (resp && Array.isArray(resp.media)) {
            resolve(resp.media.map((m) => m.url).filter(Boolean));
            return;
          }
          resolve([]);
        });
      } catch (e) {
        resolve([]);
      }
    };
    if (opts && opts.tabId != null) {
      sendTo(opts.tabId);
    } else {
      api.tabs.query({ active: true, currentWindow: true }, (tabs) => {
        if (tabs && tabs[0] && tabs[0].id != null) sendTo(tabs[0].id);
        else resolve([]);
      });
    }
  });
}

// Messages
function rebuildMenus(enabled) {
  if (enabled) {
    loadSettings().then(() => {
      if (settings.contextMenus) buildMenus();
    });
    return;
  }
  const run = () => removeAllMenus();
  menusBuildChain = menusBuildChain.then(run, run);
}

function isOwnContentSender(sender) {
  if (!sender || sender.id !== api.runtime.id) return false;
  return !!(sender.tab || /^(chrome-extension|moz-extension):/i.test(String(sender.url || "")));
}

function fileNameFromUrl(url) {
  try {
    return decodeURIComponent(new URL(url, "https://example.invalid/").pathname.split("/").pop() || "");
  } catch (e) {
    return "";
  }
}

function interceptFallback(reason) {
  return { accepted: false, fallback: true, reason };
}

api.runtime.onMessage.addListener((request, sender, sendResponse) => {
  if (request && request.action === "getStatus") {
    Promise.all([getCurrentEnabledState(), httpPing()]).then(([enabled, reachable]) => {
      try {
        sendResponse({ enabled, reachable, settings, extensionId: api.runtime.id });
      } catch (e) {}
    });
    return true;
  }

  if (request && request.action === "getToken") {
    ensureApiToken().then((token) => {
      try {
        sendResponse({ token: token || "" });
      } catch (e) {}
    });
    return true;
  }

  if (request && request.action === "getSettings") {
    loadSettings().then(() => {
      try {
        sendResponse({ settings });
      } catch (e) {}
    });
    return true;
  }

  if (request && request.action === "setSettings") {
    saveSettings(request.settings || {});
    if (request.settings && request.settings.contextMenus !== undefined) {
      rebuildMenus(request.settings.contextMenus);
    }
    sendResponse({ settings });
    return true;
  }

  if (request && request.action === "toggle") {
    const enabled = Boolean(request.enabled);
    setCurrentEnabledState(enabled);
    sendResponse({ enabled });
    return true;
  }

  if (request && request.action === "pingCapture") {
    Promise.all([getCurrentEnabledState(), loadSettings()]).then(([on]) => {
      sendResponse({
        enabled: !!on && settings.autoCapture !== false,
        captureEveryLink: !!settings.captureEveryLink
      });
    }).catch(() => sendResponse({ enabled: false, captureEveryLink: false }));
    return true;
  }

  if (request && request.action === "sendUrl") {
    contextFor(request || {}, sender && sender.tab, sender).then((ctx) =>
      dispatch(request.url, request.filename || "", request.path || "", request.format || settings.defaultFormat,
        { ...ctx, bypassFilter: true })
    ).then((done) => sendResponse({ success: done })).catch(() => sendResponse({ success: false }));
    return true;
  }

  if (request && request.action === "sendBatch") {
    contextFor(request || {}, sender && sender.tab, sender).then((ctx) =>
      dispatchBatch(request.urls || [], request.filenamePrefix || "", request.format || settings.defaultFormat,
        { ...ctx, bypassFilter: true })
    ).then((r) => sendResponse({ success: !!r.accepted, count: r.count })).catch(() => sendResponse({ success: false, count: 0 }));
    return true;
  }

  if (request && request.action === "collectPageMedia") {
    collectPageMedia(sender && sender.tab ? { tabId: sender.tab.id } : {}).then((list) => {
      sendResponse({ media: list });
    });
    return true;
  }

  if (request && request.action === "openCopper") {
    launchCopper();
    sendResponse({ success: true });
    return true;
  }

  if (request && request.action === "openManager") {
    openStatusTab(false);
    sendResponse({ success: true });
    return true;
  }

  if (request && request.action === "interceptClick") {
    if (!isOwnContentSender(sender)) {
      sendResponse(interceptFallback("sender"));
      return true;
    }
    const url = cleanString(request.url, 4096);
    const force = !!request.force;
    const mods = request.modifiers || {};
    if (mods.alt || mods.ctrl || mods.meta || mods.shift || !/^(https?|ftp|magnet):/i.test(url)) {
      // Modified clicks and non-download schemes belong to the browser.
      sendResponse(interceptFallback("click"));
      return true;
    }
    Promise.all([getCurrentEnabledState(), loadSettings()]).then(async ([on]) => {
      if (!on || (!settings.autoCapture && !force)) {
        sendResponse(interceptFallback("disabled"));
        return;
      }
      const filename = cleanString(request.filename || fileNameFromUrl(url), 512);
      const everyLink = force || !!settings.captureEveryLink;
      if (/^https?:/i.test(url) && !everyLink) {
        // Smart mode still honours the extension's include/exclude config; the
        // app applies its own filter unless bypassFilter is set.
        const cfg = await fetchFilterConfig();
        if (!shouldCaptureExtension(extOfUrlOrName(url, filename), cfg)) {
          sendResponse(interceptFallback("filtered"));
          return;
        }
      }
      const ctx = await contextFor(request, sender.tab, sender);
      const result = await dispatchWithResult(makeTask(url, {
        ...ctx,
        filename,
        format: request.format || "",
        bypassFilter: everyLink
      }));
      if (result.accepted) {
        sendResponse({ accepted: true, prevent: true });
      } else {
        if (settings.notifyOnFail) notifyDispatchFailed(result);
        sendResponse(interceptFallback("failed"));
      }
    }).catch(() => sendResponse(interceptFallback("error")));
    return true;
  }

  if (request && request.action === "interceptBlob") {
    if (!isOwnContentSender(sender) || !/^(blob|data):/i.test(cleanString(request.url, 4096))) {
      sendResponse(interceptFallback("blob-url"));
      return true;
    }
    Promise.all([getCurrentEnabledState(), loadSettings()]).then(async ([on]) => {
      if (!on || !settings.blobCapture) {
        sendResponse(interceptFallback("blob-disabled"));
        return;
      }
      const ctx = await contextFor(request, sender.tab, sender);
      const result = await sendBlob({
        ...makeTask(request.url, { ...ctx, filename: request.filename || "" }),
        data: request.data
      });
      if (result.accepted) {
        sendResponse({ accepted: true, prevent: true });
      } else {
        if (settings.notifyOnFail) notifyDispatchFailed(result);
        sendResponse(interceptFallback("blob-failed"));
      }
    }).catch(() => sendResponse(interceptFallback("error")));
    return true;
  }

  return false;
});

api.action.onClicked.addListener(() => {
  openStatusTab(false);
});

loadSettings().then(() => {
  const enabledPromise = getCurrentEnabledState();
  enabledPromise.then((enabled) => {
    if (settings.contextMenus && enabled) buildMenus();
  });
  ensureApiToken();
});
