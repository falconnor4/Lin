// web/coi.js: cross-origin isolation for a host that cannot send the headers (GitHub Pages).
//
// A page gets SharedArrayBuffer -- and with it Lin's threaded engine (web/build.sh, THREADS) -- only when it is
// served with  Cross-Origin-Opener-Policy: same-origin  and  Cross-Origin-Embedder-Policy: require-corp.  A static
// host that sets no headers can still get them from a service worker: this file, registered by the page, answers
// every request of the pages it controls with the response plus those headers.  The first visit loads without it,
// registers it, and reloads once under it; a browser with no service workers (or a private window that refuses
// them) keeps the page as it is, and the page then runs the one-thread engine.
//
// The same file is both halves: loaded as a page script (<script src="coi.js">), it registers itself; run as the
// worker, it rewrites the responses.  Every resource the pages load is same-origin, which require-corp allows.
if (typeof window === 'undefined') {
  self.addEventListener('install', () => self.skipWaiting());
  self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));
  self.addEventListener('fetch', (e) => {
    const r = e.request;
    if (r.cache === 'only-if-cached' && r.mode !== 'same-origin') return;   // (a devtools request the worker may not make)
    e.respondWith(fetch(r).then((res) => {
      if (res.status === 0) return res;                                    // (an opaque response: passed on as it is)
      const h = new Headers(res.headers);
      h.set('Cross-Origin-Opener-Policy', 'same-origin');
      h.set('Cross-Origin-Embedder-Policy', 'require-corp');
      h.set('Cross-Origin-Resource-Policy', 'same-origin');
      return new Response(res.body, { status: res.status, statusText: res.statusText, headers: h });
    }));
  });
} else if (!window.crossOriginIsolated && window.isSecureContext && 'serviceWorker' in navigator) {
  const src = document.currentScript && document.currentScript.src;
  // (reload once: if the page is still not isolated after that, the browser will not do it, and asking again loops)
  let tried = false; try { tried = sessionStorage.getItem('coi-reloaded') === '1'; } catch {}
  if (src && !tried) {
    navigator.serviceWorker.register(src).then((reg) => {
      const go = () => { try { sessionStorage.setItem('coi-reloaded', '1'); } catch {} location.reload(); };
      // (in charge already -- the page was loaded around it -- or once it claims the page)
      if (navigator.serviceWorker.controller) go();
      else navigator.serviceWorker.addEventListener('controllerchange', go, { once: true });
      void reg;
    }).catch(() => {});
  }
} else if (window.crossOriginIsolated) {
  try { sessionStorage.removeItem('coi-reloaded'); } catch {}
}
