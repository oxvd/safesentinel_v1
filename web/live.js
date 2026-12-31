/* Safe Sentinel client-friendly Live Overview.
   Polls /api/live/overview for cameras + plain alerts, keeps camera previews
   updating continuously, and opens a plain-language event detail modal. */
(function () {
  'use strict';

  var state = {
    me: null,
    csrf: '',
    role: '',
    overview: null,
    cameraKey: '',
    listKey: '',
    mux: null,
    overlays: {},
    overlayBusy: {},
    overviewTimer: null,
    overlayTimer: null,
    clockTimer: null,
    modalEventId: null,
    modalEvent: null,
    modalCard: null,
    modalTimer: null,
    modalKey: '',
    lastOverviewOk: false
  };

  function $(id) { return document.getElementById(id); }

  function el(tag, className, text) {
    var node = document.createElement(tag);
    if (className) { node.className = className; }
    if (text !== undefined && text !== null) { node.textContent = String(text); }
    return node;
  }

  function clear(node) {
    while (node && node.firstChild) { node.removeChild(node.firstChild); }
  }

  function formatTime(utc) {
    if (!utc) { return '—'; }
    var date = new Date(utc);
    if (isNaN(date.getTime())) { return String(utc); }
    return date.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  }

  function formatDateTime(utc) {
    if (!utc) { return '—'; }
    var date = new Date(utc);
    if (isNaN(date.getTime())) { return String(utc); }
    return date.toLocaleString([], { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit', second: '2-digit' });
  }

  function capitalize(text) {
    text = String(text || '');
    return text ? text.charAt(0).toUpperCase() + text.slice(1) : '';
  }

  function getJson(path) {
    return fetch(path, { credentials: 'same-origin', cache: 'no-store' }).then(function (response) {
      if (response.status === 401) {
        window.location.href = '/';
        throw new Error('Session expired');
      }
      if (!response.ok) { throw new Error('Request failed (' + response.status + ')'); }
      return response.json();
    });
  }

  function sendJson(method, path, body) {
    return fetch(path, {
      method: method,
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': state.csrf },
      body: JSON.stringify(body || {})
    }).then(function (response) {
      return response.text().then(function (text) {
        var data = null;
        try { data = text ? JSON.parse(text) : {}; } catch (err) { data = null; }
        if (!response.ok) {
          var message = data && data.error && data.error.message ? data.error.message : ('Request failed (' + response.status + ')');
          throw new Error(message);
        }
        return data;
      });
    });
  }

  function updateClock() {
    var now = new Date();
    $('live-clock').textContent = now.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  }

  function cardForEvent(eventId) {
    var overview = state.overview || {};
    var pools = [overview.alerts || [], overview.recent_events || []];
    for (var p = 0; p < pools.length; p++) {
      for (var i = 0; i < pools[p].length; i++) {
        if (pools[p][i] && pools[p][i].event_id === eventId) { return pools[p][i]; }
      }
    }
    return null;
  }

  function snapshotSrc(card) {
    if (!card || !card.snapshot_url) { return ''; }
    // Event snapshots are immutable, so the same URL can stay in the browser
    // cache across list refreshes (no cache-busting query).
    return card.snapshot_url;
  }

  function makeThumb(card) {
    if (card && card.has_snapshot && card.snapshot_url) {
      var img = el('img', 'live-thumb');
      img.alt = '';
      img.loading = 'lazy';
      img.src = snapshotSrc(card);
      img.addEventListener('error', function () {
        img.replaceWith(el('div', 'live-thumb-missing', 'No picture'));
      });
      return img;
    }
    return el('div', 'live-thumb-missing', 'No picture');
  }

  function renderNotices(notices) {
    var box = $('live-notices');
    clear(box);
    (notices || []).forEach(function (notice) {
      box.appendChild(el('div', 'live-notice', notice.message || ''));
    });
  }

  function renderStatus(overview) {
    var pill = $('live-status-pill');
    var text = $('live-status-text');
    var active = Number(overview.unresolved_count || 0);
    var cameras = overview.cameras || { total: 0, online: 0 };
    pill.classList.remove('good', 'warn', 'bad');
    if (active > 0) {
      pill.classList.add('warn');
      text.textContent = active + (active === 1 ? ' alert needs attention' : ' alerts need attention');
    } else {
      pill.classList.add('good');
      text.textContent = 'All quiet · ' + Number(cameras.online || 0) + ' of ' + Number(cameras.total || 0) + ' cameras online';
    }
  }

  function makeCameraTile(camera) {
    var tile = el('article', 'live-camera');
    tile.dataset.cameraId = camera.id;
    var head = el('div', 'live-camera-head');
    head.appendChild(el('div', 'live-camera-name', camera.name || camera.id));
    var badge = el('span', 'live-camera-state', camera.state || 'unknown');
    head.appendChild(badge);
    tile.appendChild(head);

    var view = el('div', 'live-camera-view');
    var img = el('img', 'live-video hidden');
    img.alt = (camera.name || camera.id) + ' live view';
    var canvas = el('canvas', 'live-overlay hidden');
    canvas.setAttribute('aria-hidden', 'true');
    var placeholder = el('div', 'live-camera-placeholder', 'Connecting live view…');
    view.appendChild(img);
    view.appendChild(canvas);
    view.appendChild(placeholder);
    tile.appendChild(view);

    var zones = el('div', 'live-camera-zones');
    (camera.zones || []).forEach(function (zone) {
      zones.appendChild(el('span', 'live-zone-chip', zone.name || zone.id));
    });
    tile.appendChild(zones);
    return tile;
  }

  function updateCameraTile(tile, camera) {
    var badge = tile.querySelector('.live-camera-state');
    if (badge) {
      var stateText = camera.state || 'unknown';
      badge.textContent = stateText === 'streaming' ? 'Live' : stateText.replace(/_/g, ' ');
      badge.classList.toggle('streaming', stateText === 'streaming');
      badge.classList.toggle('offline', stateText !== 'streaming');
    }
    var placeholder = tile.querySelector('.live-camera-placeholder');
    if (camera.state !== 'streaming') {
      clearTileMedia(camera.id);
      if (placeholder) {
        placeholder.classList.remove('hidden');
        placeholder.textContent = camera.state === 'unknown' ? 'Connecting…' : 'Camera offline';
      }
    }
  }

  function renderCameras(overview) {
    var grid = $('live-cameras');
    var cameras = overview.camera_list || [];
    var meta = $('live-camera-meta');
    var online = Number((overview.cameras || {}).online || 0);
    meta.textContent = cameras.length + ' enabled · ' + online + ' online';
    var key = cameras.map(function (c) { return c.id; }).join('|');
    if (key !== state.cameraKey) {
      state.cameraKey = key;
      stopMux();
      clear(grid);
      if (cameras.length === 0) {
        var empty = el('div', 'live-empty');
        empty.appendChild(el('div', 'live-empty-title', 'No cameras set up yet'));
        empty.appendChild(el('div', 'live-empty-sub',
          state.role === 'admin'
            ? 'Add your first camera and choose what to watch in five simple steps.'
            : 'Ask an administrator to add a camera in Guided Setup.'));
        if (state.role === 'admin') {
          var setupLink = el('a', 'btn primary', 'Open Guided Setup');
          setupLink.href = '/#setup';
          empty.appendChild(setupLink);
        }
        grid.appendChild(empty);
        return;
      }
      cameras.forEach(function (camera) { grid.appendChild(makeCameraTile(camera)); });
    }
    cameras.forEach(function (camera) {
      var tile = grid.querySelector('[data-camera-id="' + String(camera.id).replace(/"/g, '\\"') + '"]');
      if (tile) { updateCameraTile(tile, camera); }
    });
    syncLiveMux();
  }

  function tileForCamera(cameraId) {
    var grid = $('live-cameras');
    if (!grid) { return null; }
    var tiles = grid.querySelectorAll('[data-camera-id]');
    for (var i = 0; i < tiles.length; i++) {
      if (tiles[i].dataset.cameraId === cameraId) { return tiles[i]; }
    }
    return null;
  }

  function cameraById(cameraId) {
    var list = (state.overview && state.overview.camera_list) || [];
    for (var i = 0; i < list.length; i++) {
      if (list[i] && list[i].id === cameraId) { return list[i]; }
    }
    return null;
  }

  function revokeTileUrl(tile) {
    var img = tile && tile.querySelector('img.live-video');
    if (!img) { return; }
    var oldUrl = img.dataset.objectUrl;
    img.dataset.objectUrl = '';
    if (oldUrl) { try { URL.revokeObjectURL(oldUrl); } catch (err) { /* ignore */ } }
  }

  function clearTileMedia(cameraId, placeholderText) {
    var tile = tileForCamera(cameraId);
    if (!tile) { return; }
    var img = tile.querySelector('img.live-video');
    var canvas = tile.querySelector('canvas.live-overlay');
    revokeTileUrl(tile);
    if (img) {
      img.classList.add('hidden');
      img.removeAttribute('src');
    }
    if (canvas) {
      canvas.classList.add('hidden');
      var ctx = canvas.getContext('2d');
      if (ctx) { ctx.clearRect(0, 0, canvas.width, canvas.height); }
    }
    var placeholder = tile.querySelector('.live-camera-placeholder');
    if (placeholder) {
      placeholder.classList.remove('hidden');
      placeholder.textContent = placeholderText || 'Live view paused';
    }
  }

  function showLiveFrame(cameraId, jpegBytes) {
    var tile = tileForCamera(cameraId);
    if (!tile) { return; }
    var img = tile.querySelector('img.live-video');
    if (!img) { return; }
    var blob = new Blob([jpegBytes], { type: 'image/jpeg' });
    var url = URL.createObjectURL(blob);
    var oldUrl = img.dataset.objectUrl;
    img.dataset.objectUrl = url;
    img.src = url;
    img.classList.remove('hidden');
    var canvas = tile.querySelector('canvas.live-overlay');
    if (canvas) { canvas.classList.remove('hidden'); }
    var placeholder = tile.querySelector('.live-camera-placeholder');
    if (placeholder) { placeholder.classList.add('hidden'); }
    tile.dataset.hasPreview = '1';
    if (oldUrl) {
      setTimeout(function () {
        try { URL.revokeObjectURL(oldUrl); } catch (err) { /* ignore */ }
      }, 1000);
    }
  }

  function appendBytes(a, b) {
    if (!a || !a.length) { return b.slice(); }
    var out = new Uint8Array(a.length + b.length);
    out.set(a, 0);
    out.set(b, a.length);
    return out;
  }

  function indexOfBytes(haystack, needle, from) {
    outer:
    for (var i = from; i <= haystack.length - needle.length; i++) {
      for (var j = 0; j < needle.length; j++) {
        if (haystack[i + j] !== needle[j]) { continue outer; }
      }
      return i;
    }
    return -1;
  }

  function decodeAsciiBytes(bytes) {
    var text = '';
    for (var i = 0; i < bytes.length; i++) { text += String.fromCharCode(bytes[i]); }
    return text;
  }

  var kMuxBoundary = [45, 45, 115, 115, 102, 114, 97, 109, 101, 13, 10]; // --ssframe\r\n
  var kMuxHeaderEnd = [13, 10, 13, 10];

  function consumeMuxBytes(buffer) {
    var offset = 0;
    for (;;) {
      var start = indexOfBytes(buffer, kMuxBoundary, offset);
      if (start < 0) {
        var keep = Math.min(buffer.length, kMuxBoundary.length - 1);
        return buffer.slice(buffer.length - keep);
      }
      var headerStart = start + kMuxBoundary.length;
      var headerEnd = indexOfBytes(buffer, kMuxHeaderEnd, headerStart);
      if (headerEnd < 0) { return buffer.slice(start); }
      var headerText = decodeAsciiBytes(buffer.subarray(headerStart, headerEnd));
      var lengthMatch = /Content-Length:\s*(\d+)/i.exec(headerText);
      var cameraMatch = /X-Camera-Id:\s*([^\r\n;]+)/i.exec(headerText);
      if (!lengthMatch || !cameraMatch) {
        offset = headerEnd + kMuxHeaderEnd.length;
        continue;
      }
      var length = Number(lengthMatch[1]);
      var dataStart = headerEnd + kMuxHeaderEnd.length;
      var dataEnd = dataStart + length;
      if (!isFinite(length) || length <= 0 || buffer.length < dataEnd + 2) {
        return buffer.slice(start);
      }
      showLiveFrame(cameraMatch[1].trim(), buffer.slice(dataStart, dataEnd));
      offset = dataEnd + 2;
    }
  }

  function stopMux() {
    var mux = state.mux;
    state.mux = null;
    if (mux) {
      mux.active = false;
      if (mux.retryTimer) { clearTimeout(mux.retryTimer); mux.retryTimer = null; }
      try { mux.controller.abort(); } catch (err) { /* ignore */ }
    }
    var list = (state.overview && state.overview.camera_list) || [];
    list.forEach(function (camera) {
      if (camera) { clearTileMedia(camera.id, 'Live view paused'); }
    });
  }

  function startMux(cameraIds, key) {
    if (state.mux || document.hidden || cameraIds.length === 0) { return; }
    var mux = { active: true, key: key, controller: new AbortController(), retryTimer: null };
    state.mux = mux;
    (async function readMux() {
      try {
        var response = await fetch('/api/live/stream.mjpg?cameras=' + encodeURIComponent(cameraIds.join(',')),
          { credentials: 'same-origin', cache: 'no-store', signal: mux.controller.signal });
        if (response.status === 401) { window.location.href = '/'; return; }
        if (!response.ok || !response.body) { throw new Error('Live stream unavailable'); }
        var reader = response.body.getReader();
        var buffer = new Uint8Array(0);
        while (mux.active) {
          var chunk = await reader.read();
          if (chunk.done) { break; }
          buffer = appendBytes(buffer, chunk.value);
          buffer = consumeMuxBytes(buffer);
        }
      } catch (err) {
        /* reconnect below unless aborted */
      }
      if (!mux.active || state.mux !== mux) { return; }
      mux.active = false;
      state.mux = null;
      var list = (state.overview && state.overview.camera_list) || [];
      list.forEach(function (camera) {
        if (camera && camera.state === 'streaming') {
          clearTileMedia(camera.id, 'Reconnecting live view…');
        }
      });
      mux.retryTimer = setTimeout(function () {
        if (state.mux === mux) { return; }
        syncLiveMux();
      }, 1500);
    })();
  }

  function syncLiveMux() {
    if (document.hidden) {
      stopMux();
      return;
    }
    var list = (state.overview && state.overview.camera_list) || [];
    var streaming = list.filter(function (camera) { return camera && camera.state === 'streaming'; });
    if (!list.length || !streaming.length) {
      stopMux();
      return;
    }
    var key = list.map(function (camera) { return camera.id; }).join('|');
    if (state.mux && state.mux.active && state.mux.key === key) { return; }
    stopMux();
    startMux(list.map(function (camera) { return camera.id; }), key);
  }

  function drawLiveOverlay(cameraId, overlay) {
    var tile = tileForCamera(cameraId);
    if (!tile) { return; }
    var canvas = tile.querySelector('canvas.live-overlay');
    if (!canvas) { return; }
    var rect = canvas.getBoundingClientRect();
    if (rect.width < 2 || rect.height < 2) { return; }
    var dpr = window.devicePixelRatio || 1;
    var pixelW = Math.max(1, Math.round(rect.width * dpr));
    var pixelH = Math.max(1, Math.round(rect.height * dpr));
    if (canvas.width !== pixelW || canvas.height !== pixelH) {
      canvas.width = pixelW;
      canvas.height = pixelH;
    }
    var ctx = canvas.getContext('2d');
    if (!ctx) { return; }
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, rect.width, rect.height);
    if (!overlay) { return; }
    var sourceW = Number(overlay.width) || 16;
    var sourceH = Number(overlay.height) || 9;
    var scale = Math.min(rect.width / sourceW, rect.height / sourceH);
    var drawW = sourceW * scale;
    var drawH = sourceH * scale;
    var offsetX = (rect.width - drawW) / 2;
    var offsetY = (rect.height - drawH) / 2;
    function px(x) { return offsetX + Number(x || 0) * drawW; }
    function py(y) { return offsetY + Number(y || 0) * drawH; }

    (overlay.zones || []).forEach(function (zone) {
      var polygon = zone && zone.polygon;
      if (!polygon || polygon.length < 3) { return; }
      ctx.beginPath();
      polygon.forEach(function (point, index) {
        if (index === 0) { ctx.moveTo(px(point[0]), py(point[1])); }
        else { ctx.lineTo(px(point[0]), py(point[1])); }
      });
      ctx.closePath();
      ctx.fillStyle = 'rgba(52, 211, 153, 0.10)';
      ctx.fill();
      ctx.strokeStyle = 'rgba(52, 211, 153, 0.9)';
      ctx.lineWidth = 1.5;
      ctx.setLineDash([5, 4]);
      ctx.stroke();
      ctx.setLineDash([]);
      if (zone.name) {
        ctx.font = '11px system-ui, -apple-system, sans-serif';
        ctx.fillStyle = 'rgba(6, 18, 14, 0.78)';
        var labelW = ctx.measureText(String(zone.name)).width + 8;
        var zx = Math.min(rect.width - labelW - 2, Math.max(2, px(polygon[0][0])));
        var zy = Math.min(rect.height - 18, Math.max(2, py(polygon[0][1])));
        ctx.fillRect(zx, zy, labelW, 15);
        ctx.fillStyle = '#6ee7b7';
        ctx.fillText(String(zone.name), zx + 4, zy + 11);
      }
    });

    (overlay.boxes || []).forEach(function (box) {
      var x1 = px(box.x1), y1 = py(box.y1), x2 = px(box.x2), y2 = py(box.y2);
      if (x2 - x1 < 1 || y2 - y1 < 1) { return; }
      var color = box.highlight ? '#fb923c' : '#22c55e';
      ctx.strokeStyle = color;
      ctx.lineWidth = 2;
      ctx.strokeRect(x1, y1, x2 - x1, y2 - y1);
      if (box.label) {
        ctx.font = '11px system-ui, -apple-system, sans-serif';
        var textW = ctx.measureText(String(box.label)).width + 8;
        var textTop = Math.max(0, y1 - 16);
        ctx.fillStyle = color;
        ctx.fillRect(x1, textTop, textW, 15);
        ctx.fillStyle = '#07110d';
        ctx.fillText(String(box.label), x1 + 4, textTop + 11);
      }
    });
  }

  async function pollOverlay(camera) {
    if (state.overlayBusy[camera.id]) { return; }
    if (camera.state !== 'streaming') { return; }
    state.overlayBusy[camera.id] = true;
    try {
      var response = await fetch('/api/cameras/' + encodeURIComponent(camera.id) + '/live/overlay?t=' + Date.now(), {
        credentials: 'same-origin', cache: 'no-store'
      });
      if (response.status === 401) { window.location.href = '/'; return; }
      if (!response.ok) { return; }
      var overlay = await response.json();
      state.overlays[camera.id] = overlay;
      drawLiveOverlay(camera.id, overlay);
    } catch (err) {
      /* keep the last overlay until the next poll */
    } finally {
      state.overlayBusy[camera.id] = false;
    }
  }

  function pollOverlays() {
    if (document.hidden) { return; }
    var overview = state.overview;
    if (!overview) { return; }
    (overview.camera_list || []).forEach(function (camera) { pollOverlay(camera); });
  }

  function makeAlertItem(card, recent) {
    var item = el('button', 'live-alert-item severity-' + (card.severity || 'medium'));
    if (recent) { item.classList.add('live-recent-item'); }
    item.type = 'button';
    item.appendChild(makeThumb(card));
    var body = el('div', 'live-item-body');
    body.appendChild(el('div', 'live-item-title', card.title || 'Activity'));
    var sub = [card.subtitle || card.camera_name || '', card.detected && !recent ? ('Detected: ' + card.detected) : ''].filter(Boolean).join(' · ');
    body.appendChild(el('div', 'live-item-sub', sub));
    var foot = el('div', 'live-item-time');
    foot.appendChild(el('span', '', formatTime(card.started_at_utc)));
    if (recent) {
      var label = card.operator_status === 'confirmed' ? 'Checked'
        : card.operator_status === 'authorized' ? 'Authorized'
        : card.operator_status === 'false_positive' ? 'Ignored'
        : card.event_state === 'active' ? 'Live now' : 'Unreviewed';
      foot.appendChild(el('span', 'live-badge ' + (card.severity || ''), label));
    }
    body.appendChild(foot);
    item.appendChild(body);
    item.addEventListener('click', function () { openEvent(card.event_id); });
    return item;
  }

  function renderLists(overview) {
    var alerts = overview.alerts || [];
    $('live-alert-count').textContent = String(alerts.length);
    // Only rebuild the lists when something actually changed: rebuilding every
    // poll re-created every thumbnail and made the live page feel heavy.
    var recent = overview.recent_events || [];
    var keyParts = { a: [], r: [] };
    ['event_id', 'title', 'subtitle', 'detected', 'severity', 'operator_status', 'event_state', 'started_at_utc', 'has_snapshot'].forEach(function (field) {
      keyParts.a.push(alerts.map(function (item) { return item ? item[field] : null; }));
      keyParts.r.push(recent.map(function (item) { return item ? item[field] : null; }));
    });
    var listKey = JSON.stringify(keyParts);
    if (listKey === state.listKey) { return; }
    state.listKey = listKey;
    var alertBox = $('live-active-alerts');
    clear(alertBox);
    if (alerts.length === 0) {
      alertBox.appendChild(el('div', 'live-quiet', 'All quiet. Nothing needs your attention.'));
    } else {
      alerts.forEach(function (card) { alertBox.appendChild(makeAlertItem(card, false)); });
    }
    var recentBox = $('live-recent');
    clear(recentBox);
    if (recent.length === 0) {
      recentBox.appendChild(el('div', 'live-quiet', 'No activity yet.'));
    } else {
      recent.forEach(function (card) { recentBox.appendChild(makeAlertItem(card, true)); });
    }
  }

  async function refreshOverview() {
    if (document.hidden) { return; }
    try {
      var overview = await getJson('/api/live/overview');
      state.overview = overview;
      state.lastOverviewOk = true;
      $('live-site-name').textContent = (overview.site_name || 'Live Overview');
      renderStatus(overview);
      renderNotices(overview.notices);
      renderCameras(overview);
      renderLists(overview);
      if (state.modalEventId) { refreshModal(); }
    } catch (err) {
      state.lastOverviewOk = false;
      var pill = $('live-status-pill');
      pill.classList.remove('good', 'warn', 'bad');
      pill.classList.add('bad');
      $('live-status-text').textContent = 'Connection lost — retrying…';
    }
  }

  function detectedSummary(event) {
    var names = [];
    try {
      var subjects = event.subjects;
      if (typeof subjects === 'string') { subjects = JSON.parse(subjects); }
      if (Array.isArray(subjects)) {
        subjects.forEach(function (subject) {
          if (!subject || typeof subject !== 'object') { return; }
          var name = subject.class_name || subject['class'];
          if (name && names.indexOf(name) === -1) { names.push(String(name)); }
        });
      }
    } catch (err) { /* ignore */ }
    if (names.length === 0) { return 'Activity'; }
    return names.map(capitalize).join(', ');
  }

  function closeModal() {
    state.modalEventId = null;
    state.modalEvent = null;
    state.modalCard = null;
    state.modalKey = '';
    if (state.modalTimer) { clearInterval(state.modalTimer); state.modalTimer = null; }
    clear($('live-modal-root'));
    try {
      history.replaceState(null, '', window.location.pathname + window.location.search);
    } catch (err) { /* ignore */ }
  }

  function setModalHash(eventId) {
    try {
      history.replaceState(null, '', window.location.pathname + window.location.search + '#event=' + encodeURIComponent(eventId));
    } catch (err) { /* ignore */ }
  }

  function openEvent(eventId) {
    if (!eventId) { return; }
    state.modalEventId = eventId;
    state.modalCard = cardForEvent(eventId);
    state.modalKey = '';
    setModalHash(eventId);
    refreshModal();
    if (state.modalTimer) { clearInterval(state.modalTimer); }
    state.modalTimer = setInterval(refreshModal, 1500);
  }

  async function refreshModal() {
    var eventId = state.modalEventId;
    if (!eventId) { return; }
    try {
      var event = await getJson('/api/events/' + encodeURIComponent(eventId));
      if (state.modalEventId !== eventId) { return; }
      state.modalEvent = event;
      var card = cardForEvent(eventId) || state.modalCard;
      state.modalCard = card;
      renderModal(event, card);
    } catch (err) {
      if (state.modalEventId === eventId) {
        var root = $('live-modal-root');
        clear(root);
        var backdrop = el('div', 'live-modal-backdrop');
        var modal = el('div', 'live-modal');
        modal.appendChild(el('div', 'live-error', err.message || 'Could not load event'));
        var close = el('button', 'btn small', 'Close');
        close.type = 'button';
        close.addEventListener('click', closeModal);
        modal.appendChild(close);
        backdrop.appendChild(modal);
        backdrop.addEventListener('click', function (e) { if (e.target === backdrop) { closeModal(); } });
        root.appendChild(backdrop);
      }
    }
  }

  function renderModalMedia(container, event, card) {
    clear(container);
    var clipReady = event.has_clip && event.clip_status === 'ready';
    if (clipReady) {
      var video = el('video');
      video.controls = true;
      video.autoplay = true;
      video.muted = true;
      video.loop = true;
      video.playsInline = true;
      video.src = event.clip_url + '?t=' + Date.now();
      video.addEventListener('error', function () {
        if (event.has_snapshot && card) {
          clear(container);
          var img = el('img');
          img.alt = 'Event snapshot';
          img.src = snapshotSrc(card);
          container.appendChild(img);
        }
      });
      container.appendChild(video);
      var played = video.play();
      if (played && played.catch) { played.catch(function () {}); }
      return;
    }
    if (event.has_snapshot && card) {
      var img = el('img');
      img.alt = 'Event snapshot';
      img.src = snapshotSrc(card);
      container.appendChild(img);
    } else {
      container.appendChild(el('div', 'live-camera-placeholder', 'Snapshot unavailable'));
    }
    if (event.clip_status === 'pending') {
      container.appendChild(el('div', 'live-modal-pending', 'Clip ready in a few seconds…'));
    }
  }

  async function acknowledgeEvent(eventId, action, noteBox) {
    try {
      await sendJson('POST', '/api/events/' + encodeURIComponent(eventId) + '/ack', { action: action });
      if (window.SSAlerts && typeof window.SSAlerts.dismiss === 'function') {
        window.SSAlerts.dismiss(eventId);
      }
      window.dispatchEvent(new CustomEvent('ss-alert-acked', { detail: { eventId: eventId } }));
      closeModal();
      refreshOverview();
    } catch (err) {
      if (noteBox) { noteBox.textContent = err.message || 'Could not save'; noteBox.classList.remove('hidden'); }
    }
  }

  function renderModal(event, card) {
    var key = [eventIdOf(event), event.clip_status || '', String(!!event.has_clip), String(!!event.has_snapshot), event.event_state || '', event.operator_status || '', card ? card.title : ''].join('|');
    if (state.modalKey === key) { return; }
    state.modalKey = key;
    var root = $('live-modal-root');
    clear(root);
    var backdrop = el('div', 'live-modal-backdrop');
    var modal = el('div', 'live-modal');

    var head = el('div', 'live-modal-head');
    var heading = el('div');
    heading.appendChild(el('h2', '', (card && card.title) || detectedSummary(event) + (event.zone_name ? ' near ' + event.zone_name : '')));
    var subParts = [];
    if (event.camera_name) { subParts.push(event.camera_name); }
    if (event.zone_name) { subParts.push(event.zone_name); }
    heading.appendChild(el('div', 'muted small', subParts.join(' · ')));
    head.appendChild(heading);
    var close = el('button', 'live-modal-close', '×');
    close.type = 'button';
    close.setAttribute('aria-label', 'Close');
    close.addEventListener('click', closeModal);
    head.appendChild(close);
    modal.appendChild(head);

    var grid = el('div', 'live-modal-grid');
    var media = el('div', 'live-modal-media');
    renderModalMedia(media, event, card);
    grid.appendChild(media);

    var info = el('div', 'live-modal-info');
    var dl = el('dl');
    function kv(label, value) {
      dl.appendChild(el('dt', '', label));
      dl.appendChild(el('dd', '', value === undefined || value === null || value === '' ? '—' : value));
    }
    kv('Detected', (card && card.detected) || detectedSummary(event));
    kv('Where', [event.zone_name, event.camera_name].filter(Boolean).join(' · ') || event.camera_id);
    kv('When', formatDateTime(event.started_at_utc));
    if (event.closed_at_utc) {
      var duration = Math.max(0, Math.round((new Date(event.closed_at_utc).getTime() - new Date(event.started_at_utc).getTime()) / 1000));
      kv('Duration', duration + ' seconds');
    }
    kv('Status', (event.operator_status === 'unreviewed' ? 'Needs review' : capitalize(String(event.operator_status || '').replace('_', ' '))));
    info.appendChild(dl);

    if (card && card.why) {
      info.appendChild(el('div', 'live-modal-reason', card.why));
    }
    var errorBox = el('div', 'live-error hidden');
    if (state.role === 'operator' || state.role === 'admin') {
      var actions = el('div', 'live-modal-actions');
      var checked = el('button', 'btn primary', 'Checked / Handled');
      checked.type = 'button';
      checked.addEventListener('click', function () { acknowledgeEvent(event.event_id, 'checked', errorBox); });
      var authorized = el('button', 'btn', 'Authorized / Ignore');
      authorized.type = 'button';
      authorized.addEventListener('click', function () { acknowledgeEvent(event.event_id, 'authorized', errorBox); });
      actions.appendChild(checked);
      actions.appendChild(authorized);
      info.appendChild(actions);
    }
    info.appendChild(errorBox);
    grid.appendChild(info);
    modal.appendChild(grid);
    backdrop.appendChild(modal);
    backdrop.addEventListener('click', function (e) { if (e.target === backdrop) { closeModal(); } });
    root.appendChild(backdrop);
  }

  function eventIdOf(event) { return event && (event.event_id || event.id) || ''; }

  function bindEvents() {
    $('live-sound').addEventListener('click', function () {
      var alerts = window.SSAlerts;
      var enabled = alerts && typeof alerts.soundEnabled === 'function' ? alerts.soundEnabled() : true;
      enabled = !enabled;
      if (alerts && typeof alerts.setSoundEnabled === 'function') { alerts.setSoundEnabled(enabled); }
      $('live-sound').textContent = 'Sound: ' + (enabled ? 'On' : 'Off');
    });
    $('live-logout').addEventListener('click', async function () {
      try { await sendJson('POST', '/api/auth/logout', {}); } catch (err) { /* ignore */ }
      window.location.href = '/';
    });
    window.addEventListener('hashchange', function () {
      var match = /(?:^|[#&])event=([^&]+)/.exec(window.location.hash || '');
      var id = match ? decodeURIComponent(match[1]) : '';
      if (id && state.modalEventId !== id) { openEvent(id); }
      if (!id && state.modalEventId) { closeModal(); }
    });
    window.addEventListener('ss-open-event', function (event) {
      var id = event && event.detail && event.detail.eventId;
      if (id) { openEvent(id); }
    });
    window.addEventListener('ss-alert-acked', function () { refreshOverview(); });
    document.addEventListener('keydown', function (event) {
      if (event.key === 'Escape' && state.modalEventId) { closeModal(); }
    });
    document.addEventListener('visibilitychange', function () {
      if (document.hidden) {
        stopMux();
        return;
      }
      syncLiveMux();
      pollOverlays();
    });
  }

  async function boot() {
    try {
      var me = await getJson('/api/auth/me');
      state.me = me;
      state.csrf = me.csrf_token || '';
      state.role = (me.user && me.user.role) || 'viewer';
      if (me.site_name) { $('live-site-name').textContent = me.site_name; }
      if (state.role === 'admin') { $('live-admin-link').classList.remove('hidden'); }
      if (state.role === 'operator') { $('live-guard-link').classList.remove('hidden'); } else { $('live-guard-link').classList.add('hidden'); }
      var sound = window.SSAlerts && typeof window.SSAlerts.soundEnabled === 'function' ? window.SSAlerts.soundEnabled() : true;
      $('live-sound').textContent = 'Sound: ' + (sound ? 'On' : 'Off');
    } catch (err) {
      return;
    }
    bindEvents();
    updateClock();
    state.clockTimer = setInterval(updateClock, 1000);
    await refreshOverview();
    state.overviewTimer = setInterval(refreshOverview, 2500);
    state.overlayTimer = setInterval(pollOverlays, 250);
    pollOverlays();
    var match = /(?:^|[#&])event=([^&]+)/.exec(window.location.hash || '');
    if (match) { openEvent(decodeURIComponent(match[1])); }
  }

  window.addEventListener('beforeunload', function () {
    stopMux();
    if (state.overviewTimer) { clearInterval(state.overviewTimer); }
    if (state.overlayTimer) { clearInterval(state.overlayTimer); }
  });

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', boot);
  } else {
    boot();
  }
})();
