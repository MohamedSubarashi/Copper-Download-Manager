// Copper Download Manager - instant click interception (content script).
//
// Runs at document_start in every frame and grabs clicks on download links in
// the capture phase, before the browser starts its own download. The URL is
// handed to the background, which dedupes it against downloads.onCreated and
// dispatches it to the desktop app with the page's cookies/Referer. Blob and
// data: payloads are read here and uploaded to the app's /api/blob endpoint.

(() => {
  "use strict";
  if (window.__copperCaptureInstalled) return;
  window.__copperCaptureInstalled = true;

  const api =
    typeof browser !== "undefined" && browser.runtime ? browser : chrome;

  const MAX_BLOB_BYTES = 25 * 1024 * 1024;
  const MAX_BLOB_URL = Math.ceil(MAX_BLOB_BYTES / 3) * 4 + 4096;

  const DOWNLOAD_EXT = /\.(?:zip|rar|7z|tar|gz|tgz|bz2|xz|zst|lz|lzma|iso|img|dmg|cab|arj|exe|msi|msix|msu|apk|appx|deb|rpm|pkg|snap|flatpak|appimage|app|bin|dat|jar|ova|ovf|pdf|epub|mobi|azw3|azw|doc|docx|xls|xlsx|ppt|pptx|odt|ods|odp|csv|rtf|mp4|webm|mkv|mov|m4v|avi|flv|wmv|mpg|mpeg|mp3|m4a|wav|flac|aac|ogg|opus|wma|torrent|jpg|jpeg|png|gif|webp|svg|ico|heic|psd)$/i;
  const DOWNLOAD_PATH = /(?:^|\/)(?:download|downloads|dl|files|file|attachment|attachments|raw|export|api\/download)(?:\/|$)/i;
  const DOWNLOAD_QUERY = /(?:^|[?&])(?:download|dl=1|file|filename|attachment|export|save|raw=1|disposition=attachment)(?:[=&]|$)/i;

  let captureEnabled = true;
  let captureEveryLink = false;
  let suppressClickUntil = 0;
  let blobGuard = false;
  let lastIntercept = { url: "", at: 0 };
  const handledEvents = new WeakSet();

  function fileNameOf(url, anchor) {
    const attr = anchor && anchor.hasAttribute("download")
      ? (anchor.getAttribute("download") || "") : "";
    if (attr && attr !== "true") return attr.split(/[\\/]/).pop();
    try {
      const raw = new URL(url, location.href).pathname.split("/").pop() || "";
      return raw ? decodeURIComponent(raw) : "";
    } catch (e) {
      return "";
    }
  }

  // Shared with copper-bar.js through window.__copperIsDownloadUrl.
  function isDownloadUrl(url, opts) {
    const o = opts || {};
    if (typeof url !== "string" || !url) return false;
    if (/^(blob|data):/i.test(url)) return true;
    if (!/^https?:/i.test(url)) return false;
    if (o.force || captureEveryLink) return true;
    try {
      const u = new URL(url, location.href);
      const path = u.pathname;
      const tail = path.split("/").pop() || "";
      if (!tail && !u.search) return false; // plain '/' homepage
      if (u.origin === location.origin && u.pathname === location.pathname &&
          u.search === location.search && u.hash) return false; // in-page anchor
      if (DOWNLOAD_EXT.test(tail)) return true;
      if (DOWNLOAD_PATH.test(path) || /\/api\/download(?:\/|$)/i.test(path)) return true;
      if (/\/get(?:\/|$)/i.test(path) && u.search) return true;
      if (DOWNLOAD_QUERY.test(u.search)) return true;
      return false;
    } catch (e) {
      return false;
    }
  }

  function base64Of(buffer) {
    const bytes = new Uint8Array(buffer);
    const chunk = 0x8000; // chunked so apply() never overflows the call stack
    let out = "";
    for (let i = 0; i < bytes.length; i += chunk) {
      out += btoa(String.fromCharCode.apply(null, bytes.subarray(i, i + chunk)));
    }
    return out;
  }

  function prevent(event) {
    try {
      event.preventDefault();
      event.stopPropagation();
      event.stopImmediatePropagation();
    } catch (e) {}
  }

  function withGuard(fn) {
    blobGuard = true;
    try {
      fn();
    } finally {
      setTimeout(() => { blobGuard = false; }, 0);
    }
  }

  function uploadBlob(c, done) {
    const finish = (ok) => { if (typeof done === "function") done(!!ok); };
    if (typeof c.url !== "string" || c.url.length > MAX_BLOB_URL) {
      finish(false); // too big: let the browser download it
      return;
    }
    fetch(c.url).then((r) => r.arrayBuffer()).then((buf) => {
      if (!buf || buf.byteLength > MAX_BLOB_BYTES) {
        finish(false);
        return;
      }
      const data = base64Of(buf);
      try {
        api.runtime.sendMessage({
          action: "interceptBlob",
          url: c.url,
          filename: c.filename || "",
          data,
          pageUrl: location.href,
          referrer: document.referrer || location.href,
          userAgent: navigator.userAgent
        }, (reply) => {
          void api.runtime.lastError;
          finish(!!(reply && (reply.accepted || reply.prevent)));
        });
      } catch (e) {
        finish(false);
      }
    }).catch(() => finish(false));
  }

  function linkFrom(event) {
    if (!event || handledEvents.has(event)) return null;
    handledEvents.add(event);
    if (blobGuard || !captureEnabled || event.defaultPrevented || event.button !== 0) return null;
    if (event.altKey || event.ctrlKey || event.metaKey || event.shiftKey) return null;

    let el = event.target;
    if (el && el.nodeType !== 1 && el.parentElement) el = el.parentElement;
    const anchor = el && el.closest ? el.closest("a[href]") : null;
    if (!anchor || !anchor.href) return null;
    const raw = anchor.getAttribute("href") || "";
    if (!raw || raw.charAt(0) === "#") return null;

    let url;
    try {
      url = new URL(raw, location.href).href;
    } catch (e) {
      return null;
    }
    if (/^(javascript|mailto|tel):/i.test(url)) return null;
    let parsed;
    try {
      parsed = new URL(url, location.href);
    } catch (e) {
      return null;
    }
    if (parsed.origin === location.origin && parsed.pathname === location.pathname &&
        parsed.search === location.search && parsed.hash) return null;
    return { url, anchor, filename: fileNameOf(url, anchor) };
  }

  function handle(event) {
    const c = linkFrom(event);
    if (!c) return;
    const isBlob = /^(blob|data):/i.test(c.url);
    if (!isBlob && !isDownloadUrl(c.url, { force: false }) &&
        !c.anchor.hasAttribute("download")) return;
    if (lastIntercept.url === c.url && Date.now() - lastIntercept.at < 600) return;
    lastIntercept = { url: c.url, at: Date.now() };

    if (isBlob) {
      // blob:/data: downloads never reach downloads.onCreated. Claim the click
      // now, then release it to the browser if the upload is refused.
      prevent(event);
      if (event.type !== "click") suppressClickUntil = Date.now() + 1000;
      uploadBlob(c, (ok) => {
        if (!ok) withGuard(() => {
          const a = document.createElement("a");
          a.href = c.url;
          a.download = c.filename || "download";
          document.body.appendChild(a);
          a.click();
          a.remove();
        });
      });
      return;
    }

    const payload = {
      action: "interceptClick",
      url: c.url,
      pageUrl: location.href,
      referrer: document.referrer || location.href,
      userAgent: navigator.userAgent,
      filename: c.filename,
      modifiers: {
        alt: !!event.altKey,
        ctrl: !!event.ctrlKey,
        meta: !!event.metaKey,
        shift: !!event.shiftKey
      },
      force: false
    };
    try {
      api.runtime.sendMessage(payload, (reply) => {
        void api.runtime.lastError;
        if (reply && (reply.accepted || reply.prevent)) {
          prevent(event);
          if (event.type !== "click") suppressClickUntil = Date.now() + 1000;
        }
        // A refusal (or no reply) leaves the browser to navigate/download.
      });
    } catch (e) {}
  }

  // Capture-phase listeners; the guard prevents a pointerdown and its click
  // from being dispatched twice, and suppresses the click after an early claim.
  window.addEventListener("click", (event) => {
    if (Date.now() < suppressClickUntil) prevent(event);
  }, true);
  window.addEventListener("mousedown", handle, true);
  window.addEventListener("pointerdown", handle, true);
  window.addEventListener("click", handle, true);

  // Programmatic blob/data downloads (a.download + .click()) bypass real
  // pointer events, so patch that one path as well.
  const nativeClick = HTMLAnchorElement.prototype.click;
  HTMLAnchorElement.prototype.click = function () {
    const href = this.href || "";
    if (blobGuard || !/^(blob|data):/i.test(href) || !this.hasAttribute("download")) {
      return nativeClick.apply(this, arguments);
    }
    const c = { url: href, filename: fileNameOf(href, this) };
    uploadBlob(c, (ok) => {
      if (!ok) withGuard(() => nativeClick.call(this));
    });
    return undefined;
  };

  window.__copperIsDownloadUrl = isDownloadUrl;

  try {
    api.runtime.sendMessage({ action: "pingCapture" }, (reply) => {
      void api.runtime.lastError;
      if (!reply) return;
      captureEnabled = reply.enabled !== false;
      captureEveryLink = !!reply.captureEveryLink;
    });
  } catch (e) {}
})();
