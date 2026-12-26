const CACHE = 'g2810-console-v6';
const ASSETS = ['./', './index.html', './pdf.min.js', './pdf.worker.min.js', './manifest.json'];
self.addEventListener('install', e => {
  e.waitUntil(
    caches.open(CACHE)
      .then(c => Promise.all(ASSETS.map(u => c.add(u).catch(() => null))))
      .then(() => self.skipWaiting())
  );
});
self.addEventListener('activate', e => {
  e.waitUntil(
    caches.keys()
      .then(ks => Promise.all(ks.filter(k => k !== CACHE).map(k => caches.delete(k))))
      .then(() => self.clients.claim())
  );
});
self.addEventListener('fetch', e => {
  if (e.request.method !== 'GET') return; // IPP/配网 POST 直连设备
  const u = new URL(e.request.url);
  if (u.hostname !== location.hostname) return;
  const isDoc = e.request.mode === 'navigate' || u.pathname === '/' || /\/index\.html$/.test(u.pathname);
  if (isDoc) {
    /* 页面本身网络优先，避免旧版 index.html 被 SW 永久缓存导致旧 bug 不消失 */
    e.respondWith(
      fetch(e.request).then(r => {
        if (r && r.ok) { const cp = r.clone(); caches.open(CACHE).then(c => c.put(e.request, cp)).catch(() => {}); }
        return r;
      }).catch(() => caches.match(e.request))
    );
    return;
  }
  e.respondWith(caches.match(e.request).then(r => r || fetch(e.request).then(resp => {
    if (resp && resp.ok) { const cp = resp.clone(); caches.open(CACHE).then(c => c.put(e.request, cp)).catch(() => {}); }
    return resp;
  })));
});
