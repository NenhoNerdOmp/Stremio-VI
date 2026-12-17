// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Runs inside Stremio Web (on the phone and on the TV): draws the cursor, the messages and the menu,
// tells the app when a text field gets the focus (to open the on-screen keyboard) and finds where the
// D-pad should go next.
(function () {
  'use strict';
  if (window.top !== window) return;
  if (window.__stremioViLoaded) return;
  try { Object.defineProperty(window, '__stremioViLoaded', { value: true }); } catch (e) { }

  var CFG = __SP_CONFIG__;
  var wv = window.chrome && window.chrome.webview;
  if (!wv) return;
  var post = wv.postMessage.bind(wv);
  var listen = wv.addEventListener.bind(wv);

  function send(o) { try { post(JSON.stringify(o)); } catch (e) { } }

  // Without the app's player (mpv), hides the bridge so that Stremio Web uses the browser's player.
  if (CFG.html5) {
    try { delete window.chrome.webview; } catch (e) { }
    if (window.chrome && window.chrome.webview) {
      try { Object.defineProperty(window.chrome, 'webview', { value: undefined, configurable: true, writable: true }); } catch (e) { }
    }
    if (window.chrome && window.chrome.webview) {
      try {
        var oldChrome = window.chrome, nc = {};
        Object.getOwnPropertyNames(oldChrome).forEach(function (k) { if (k !== 'webview') { try { nc[k] = oldChrome[k]; } catch (e) { } } });
        Object.defineProperty(window, 'chrome', { value: nc, configurable: true, writable: true });
      } catch (e) { }
    }
  }

  // ------------------------------------------------------------------ interface
  var host = null, root = null, curEl = null, toastEl = null, helpEl = null, menuEl = null, toastTimer = 0;
  var CSS =
    ':host{all:initial}' +
    '.cur{position:fixed;left:0;top:0;width:22px;height:22px;margin:-11px 0 0 -11px;box-sizing:border-box;border-radius:50%;' +
    'background:rgba(255,255,255,.38);border:3px solid #7b5bf5;box-shadow:0 0 0 2px rgba(0,0,0,.55),0 2px 10px rgba(0,0,0,.55);' +
    'pointer-events:none;display:none;will-change:transform,opacity;transition:opacity .12s}' +
    '.cur.down{background:#7b5bf5;border-color:#fff}' +
    '.cur.idle{opacity:0;transition:opacity .6s}' +
    '.toast{position:fixed;left:50%;bottom:7%;transform:translateX(-50%);max-width:86vw;padding:9px 16px;border-radius:999px;' +
    'background:rgba(16,14,28,.92);border:1.5px solid #7b5bf5;color:#fff;font:600 14px/1.3 "Segoe UI",system-ui,sans-serif;' +
    'text-align:center;pointer-events:none;opacity:0;transition:opacity .18s}' +
    '.toast.on{opacity:1}' +
    '.help{position:fixed;left:50%;top:50%;transform:translate(-50%,-50%);width:min(92vw,560px);max-height:90vh;overflow:hidden;' +
    'box-sizing:border-box;padding:14px 16px;border-radius:16px;background:rgba(14,12,24,.95);border:1.5px solid #7b5bf5;' +
    'color:#eee;font:13px/1.35 "Segoe UI",system-ui,sans-serif;pointer-events:none;display:none;box-shadow:0 10px 40px rgba(0,0,0,.6)}' +
    '.help.on{display:block}' +
    '.help h1{margin:0 0 8px;font-size:16px;color:#fff}' +
    '.help table{border-collapse:collapse;width:100%}' +
    '.help td{padding:3px 4px;vertical-align:top}' +
    '.help td.k{white-space:nowrap;color:#c9b8ff;font-weight:700;padding-right:10px}' +
    '.help p{margin:8px 0 0;color:#bbb}' +
    '.help .f{margin-top:10px;text-align:center;color:#fff;font-weight:600}' +
    '.help .menu{margin:0 0 10px}' +
    '.help .it{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:9px 13px;margin:5px 0;' +
    'border-radius:10px;background:rgba(255,255,255,.07);border:1.5px solid transparent;color:#fff;font-weight:600;font-size:15px}' +
    '.help .it.sel{background:#7b5bf5;border-color:#fff}' +
    '.help .it .h{color:#c9b8ff;font-weight:700;font-size:13px;white-space:nowrap}' +
    '.help .it.sel .h{color:#fff}' +
    '.help.m h1{font-size:13px;color:#c9b8ff;margin:4px 0 4px}' +
    '.help.m td{padding:2px 4px;font-size:12px}' +
    '.help.m p{display:none}' +
    '.help .f2{display:none}.help.m .f2{display:block}.help.m .f1{display:none}';

  // the texts come in English and in Portuguese; the app says which one to use
  var PT = CFG.lang === 'pt';
  function tx(en, pt) { return PT ? pt : en; }

  var HELP = !PT ? [
    ['Left stick', 'move the cursor (hold L3 to go slowly)'],
    ['A', 'click (hold to drag)'],
    ['B', 'back (on the home page, twice: leave) • in full screen on the TV: back to the TV'],
    ['D-pad', 'jump between buttons and posters'],
    ['Right stick', 'scroll'],
    ['Y', 'rotate the phone'],
    ['X', 'play / pause'],
    ['LB / RB', 'seek back / forward'],
    ['LT / RT', 'volume − / +'],
    ['RB + B', 'on the TV: keep it playing and walk away'],
    ['View ⧉', 'close (on the TV: back to the console\'s games)'],
    ['Start ☰', 'options and help']
  ] : [
    ['Analógico esquerdo', 'mover a bolinha (segure L3 para ir devagar)'],
    ['A', 'clicar (segure para arrastar)'],
    ['B', 'voltar (no início, duas vezes: sair) • na tela cheia da TV: volta para a TV'],
    ['Setas (D-pad)', 'pular entre botões e pôsteres'],
    ['Analógico direito', 'rolar a tela'],
    ['Y', 'girar o celular (em pé / deitado)'],
    ['X', 'play / pause'],
    ['LB / RB', 'voltar / avançar no vídeo'],
    ['LT / RT', 'volume − / +'],
    ['RB + B', 'na TV: deixar passando e sair andando'],
    ['View ⧉', 'fechar (na TV: volta aos jogos do console)'],
    ['Start ☰', 'opções e ajuda']
  ];

  function esc(s) { return String(s).replace(/[&<>"]/g, function (c) { return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]; }); }

  function ensureUi() {
    if (!document.documentElement) return false;
    if (!host) {
      host = document.createElement('stremio-vi-ui');
      host.style.cssText = 'all:initial;position:fixed;left:0;top:0;width:0;height:0;z-index:2147483647;pointer-events:none;';
      root = host.attachShadow({ mode: 'closed' });
      var rows = HELP.map(function (r) { return '<tr><td class="k">' + esc(r[0]) + '</td><td>' + esc(r[1]) + '</td></tr>'; }).join('');
      root.innerHTML = '<style>' + CSS + '</style><div class="cur"></div><div class="toast"></div>' +
        '<div class="help"><div class="menu"></div><h1>' + tx('Stremio controls', 'Controles do Stremio') + '</h1><table>' + rows + '</table>' +
        '<p>' + tx('On the keyboard: the D-pad picks a key • A types • X deletes • Y upper case • ' +
          'LB/RB move the text cursor • Start or OK confirms • B closes the keyboard',
          'No teclado virtual: setas escolhem a tecla • A digita • X apaga • Y maiúsculas • ' +
          'LB/RB movem o cursor do texto • Start ou OK confirma • B fecha o teclado') + '</p>' +
        '<div class="f f1">' + tx('Press ', 'Aperte ') + esc(CFG.helpButton || 'Start') + tx(' to close the help', ' para fechar a ajuda') + '</div>' +
        '<div class="f f2">' + tx('D-pad picks • A confirms • B or Start closes', 'Setas escolhem • A confirma • B ou Start fecha') + '</div></div>';
      curEl = root.querySelector('.cur');
      toastEl = root.querySelector('.toast');
      helpEl = root.querySelector('.help');
      menuEl = root.querySelector('.menu');
    }
    var parent = document.fullscreenElement || document.documentElement;
    if (host.parentNode !== parent || host.nextSibling) {
      try { parent.appendChild(host); } catch (e) { }
    }
    return true;
  }

  function setCursor(m) {
    if (!ensureUi()) return;
    curEl.style.display = m.on ? 'block' : 'none';
    curEl.style.transform = 'translate(' + (+m.x || 0) + 'px,' + (+m.y || 0) + 'px)' + (m.down ? ' scale(.82)' : '');
    if (m.down) curEl.classList.add('down'); else curEl.classList.remove('down');
    // a cursor that has not moved for some seconds hides; it comes back as soon as it moves
    if (m.idle && !m.down) curEl.classList.add('idle'); else curEl.classList.remove('idle');
  }

  function showToast(text, ms) {
    if (!ensureUi()) return;
    toastEl.textContent = text;
    toastEl.classList.add('on');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { toastEl.classList.remove('on'); }, ms || 2500);
  }

  function showHelp(on) {
    if (!ensureUi()) return;
    menuEl.innerHTML = '';
    helpEl.classList.remove('m');
    if (on) helpEl.classList.add('on'); else helpEl.classList.remove('on');
  }

  // Start menu: options (picked by the app with the D-pad + A) and the help of the buttons below them
  function showMenu(m) {
    if (!ensureUi()) return;
    var items = m.items || [], sel = +m.sel || 0;
    menuEl.innerHTML = items.map(function (it, i) {
      return '<div class="it' + (i === sel ? ' sel' : '') + '"><span>' + esc(it[0]) + '</span><span class="h">' + esc(it[1] || '') + '</span></div>';
    }).join('');
    if (m.show) { helpEl.classList.add('m'); helpEl.classList.add('on'); }
    else { helpEl.classList.remove('on'); helpEl.classList.remove('m'); }
  }

  document.addEventListener('fullscreenchange', function () { ensureUi(); }, true);

  // ------------------------------------------------------------ text fields
  var TEXT_TYPES = { text: 1, search: 1, email: 1, password: 1, url: 1, tel: 1, number: 1 };

  function inputType(el) { return ((el.getAttribute && el.getAttribute('type')) || 'text').toLowerCase(); }

  function isEditable(el) {
    if (!el || el.disabled || el.readOnly) return false;
    if (el.isContentEditable) return true;
    if (el.tagName === 'TEXTAREA') return true;
    if (el.tagName === 'INPUT') return !!TEXT_TYPES[inputType(el)];
    return false;
  }

  function visible(el) {
    var r = el.getBoundingClientRect();
    if (r.width < 2 || r.height < 2) return false;
    var st = getComputedStyle(el);
    return st.visibility !== 'hidden' && st.display !== 'none';
  }

  function valueOf(el) {
    var v = el.isContentEditable ? el.textContent : el.value;
    v = v == null ? '' : String(v);
    if (el.tagName === 'INPUT' && inputType(el) === 'password') return new Array(v.length + 1).join('*');
    return v;
  }

  function labelOf(el) {
    return (el.getAttribute('placeholder') || el.getAttribute('aria-label') || el.getAttribute('title') || el.getAttribute('name') || '').slice(0, 60);
  }

  var kbFor = null, kbTimer = 0;

  function openKb(el) {
    clearTimeout(kbTimer);
    kbFor = el;
    var kind = el.tagName === 'INPUT' ? inputType(el) : 'text';
    send({ sp: 'kb', open: true, kind: kind, value: valueOf(el), label: labelOf(el) });
  }

  document.addEventListener('focusin', function (e) {
    if (isEditable(e.target)) openKb(e.target);
  }, true);

  document.addEventListener('focusout', function (e) {
    if (e.target !== kbFor) return;
    clearTimeout(kbTimer);
    kbTimer = setTimeout(function () {
      var a = document.activeElement;
      if (isEditable(a)) { if (a !== kbFor) openKb(a); return; }
      kbFor = null;
      send({ sp: 'kb', open: false });
    }, 80);
  }, true);

  document.addEventListener('input', function (e) {
    if (e.target === kbFor) send({ sp: 'kbval', value: valueOf(kbFor) });
  }, true);

  function fields(scope) {
    var list = scope.querySelectorAll('input,textarea,[contenteditable=""],[contenteditable="true"]');
    return Array.prototype.filter.call(list, function (x) { return isEditable(x) && visible(x); });
  }

  function isSearchy(el) {
    if (el.tagName === 'INPUT' && inputType(el) === 'search') return true;
    var s = [el.getAttribute('placeholder'), el.getAttribute('name'), el.getAttribute('aria-label'), el.className].join(' ');
    return /search|pesquis|busca|procur/i.test(s);
  }

  function nextField(el) {
    if (isSearchy(el)) return null;
    var scope = el.form || (el.closest && el.closest('form'));
    if (!scope) {
      var p = el.parentElement;
      for (var depth = 0; p && depth < 8; depth++, p = p.parentElement) {
        if (fields(p).length >= 2) { scope = p; break; }
      }
    }
    if (!scope) return null;
    var list = fields(scope);
    var i = list.indexOf(el);
    return i >= 0 && i < list.length - 1 ? list[i + 1] : null;
  }

  function kbOk() {
    var el = document.activeElement;
    if (!isEditable(el)) { send({ sp: 'kb', open: false }); return; }
    var next = nextField(el);
    if (next) {
      next.focus();
      try { var n = (next.value || '').length; next.setSelectionRange(n, n); } catch (e) { }
      return;
    }
    send({ sp: 'enter' });
  }

  function blurActive() {
    var a = document.activeElement;
    if (a && a !== document.body && a.blur) a.blur();
  }

  // X (space) = play/pause: takes the focus away from buttons so that space does not "click" them
  window.addEventListener('keydown', function (e) {
    if (e.isTrusted && e.code === 'Space' && !isEditable(document.activeElement)) blurActive();
  }, true);

  // --------------------------------------------------------- navigation (D-pad)
  var SEL = 'a[href],button,input,select,textarea,summary,[tabindex],[role="button"],[role="link"],[role="tab"],' +
    '[role="menuitem"],[role="option"],[role="checkbox"],[role="switch"],[role="radio"],[contenteditable=""],[contenteditable="true"]';

  function candidates() {
    var out = [], els = document.querySelectorAll(SEL);
    var vw = innerWidth, vh = innerHeight;
    for (var i = 0; i < els.length; i++) {
      var el = els[i];
      if (el.disabled || el === host) continue;
      if (el.getAttribute('aria-hidden') === 'true') continue;
      var r = el.getBoundingClientRect();
      if (r.width < 6 || r.height < 6) continue;
      if (r.bottom < -vh * 3 || r.top > vh * 4 || r.right < -vw * 3 || r.left > vw * 4) continue;
      var st = getComputedStyle(el);
      if (st.visibility === 'hidden' || st.display === 'none' || parseFloat(st.opacity) === 0 || st.pointerEvents === 'none') continue;
      // on screen: check that nothing is covering it
      var cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
      if (cx >= 0 && cy >= 0 && cx < vw && cy < vh) {
        var hit = document.elementFromPoint(cx, cy);
        if (hit && hit !== el && !el.contains(hit) && !hit.contains(el)) continue;
      }
      out.push({ el: el, r: r });
    }
    // drops "boxes" that only wrap another target of the same size
    return out.filter(function (a) {
      for (var j = 0; j < out.length; j++) {
        var b = out[j];
        if (b !== a && a.el.contains(b.el) && Math.abs(a.r.width - b.r.width) < 6 && Math.abs(a.r.height - b.r.height) < 6) return false;
      }
      return true;
    });
  }

  function gap(a1, a2, b1, b2) { return a2 < b1 ? b1 - a2 : b2 < a1 ? a1 - b2 : 0; }

  function score(dir, O, r) {
    var ox = (O.left + O.right) / 2, oy = (O.top + O.bottom) / 2;
    var cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    var main, cross, off;
    if (dir === 'down') {
      if (cy <= oy + 1 || r.top <= O.top) return -1;
      main = Math.max(0, r.top - O.bottom); cross = gap(r.left, r.right, O.left, O.right); off = Math.abs(cx - ox);
    } else if (dir === 'up') {
      if (cy >= oy - 1 || r.bottom >= O.bottom) return -1;
      main = Math.max(0, O.top - r.bottom); cross = gap(r.left, r.right, O.left, O.right); off = Math.abs(cx - ox);
    } else if (dir === 'right') {
      if (cx <= ox + 1 || r.left <= O.left) return -1;
      main = Math.max(0, r.left - O.right); cross = gap(r.top, r.bottom, O.top, O.bottom); off = Math.abs(cy - oy);
    } else {
      if (cx >= ox - 1 || r.right >= O.right) return -1;
      main = Math.max(0, O.left - r.right); cross = gap(r.top, r.bottom, O.top, O.bottom); off = Math.abs(cy - oy);
    }
    return main + cross * 2.5 + off * 0.2;
  }

  function nav(dir, x, y) {
    var list = candidates();
    var cur = null, curArea = Infinity;
    list.forEach(function (c) {
      var r = c.r;
      if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
        var a = r.width * r.height;
        if (a < curArea) { curArea = a; cur = c; }
      }
    });
    var O = cur ? cur.r : { left: x, right: x, top: y, bottom: y };
    var best = null, bestS = Infinity;
    list.forEach(function (c) {
      if (c === cur || (cur && (c.el.contains(cur.el) || cur.el.contains(c.el)))) return;
      var s = score(dir, O, c.r);
      if (s >= 0 && s < bestS) { bestS = s; best = c; }
    });
    if (!best) { send({ sp: 'navscroll', dir: dir }); return; }
    var r = best.r;
    if (r.top < 0 || r.left < 0 || r.bottom > innerHeight || r.right > innerWidth) {
      try { best.el.scrollIntoView({ block: 'nearest', inline: 'nearest', behavior: 'instant' }); } catch (e) { best.el.scrollIntoView(false); }
      r = best.el.getBoundingClientRect();
    }
    var tx = Math.min(innerWidth - 2, Math.max(2, (r.left + r.right) / 2));
    var ty = Math.min(innerHeight - 2, Math.max(2, (r.top + r.bottom) / 2));
    send({ sp: 'navto', x: Math.round(tx * 10) / 10, y: Math.round(ty * 10) / 10 });
  }

  // --------------------------------------------------- click calibration
  var lastMove = null;
  window.addEventListener('mousemove', function (e) { if (e.isTrusted) lastMove = [e.clientX, e.clientY]; }, true);

  // ------------------------------------------------------- messages from the app
  listen('message', function (ev) {
    var d = ev.data;
    if (typeof d !== 'string' || d.indexOf('{"sp"') !== 0) return;
    try { ev.stopImmediatePropagation(); } catch (e) { }
    var m;
    try { m = JSON.parse(d); } catch (e) { return; }
    switch (m.sp) {
      case 'cur': setCursor(m); break;
      case 'nav': nav(m.dir, +m.x || 0, +m.y || 0); break;
      case 'kbok': kbOk(); break;
      case 'blur': blurActive(); break;
      case 'toast': showToast(m.text, m.ms); break;
      case 'help': showHelp(!!m.show); break;
      case 'menu': showMenu(m); break;
      case 'pause':
        Array.prototype.forEach.call(document.querySelectorAll('video,audio'), function (v) { try { v.pause(); } catch (e) { } });
        break;
      case 'exitfs':
        try { if (document.fullscreenElement) document.exitFullscreen().catch(function () { }); } catch (e) { }
        break;
      case 'reveal':
        var a = document.activeElement;
        if (isEditable(a)) { try { a.scrollIntoView({ block: 'center', inline: 'nearest', behavior: 'instant' }); } catch (e) { a.scrollIntoView(); } }
        break;
      case 'calib':
        send({ sp: 'calib', x: lastMove ? lastMove[0] : -1, y: lastMove ? lastMove[1] : -1 });
        break;
      case 'hello': hello(); break;
    }
  });

  // ----------------------------------------------------- size of the page
  var helloTimer = 0;
  function hello() {
    ensureUi();
    send({ sp: 'hello', w: innerWidth, h: innerHeight });
  }
  function helloSoon() { clearTimeout(helloTimer); helloTimer = setTimeout(hello, 60); }
  window.addEventListener('resize', helloSoon);
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', hello);
  else hello();
})();
