// zl 源码文档 · 公共脚本：侧边导航、页内目录、源码链接、上一页/下一页
(function () {
  'use strict';

  // 所有页面在这里登记一次，侧边栏和翻页都从这里生成
  var PAGES = [
    { group: '开始' },
    { file: 'index.html', title: '总览：架构与阅读路线' },
    { group: '核心库 src/' },
    { file: '01-mediasource.html', title: '01 流的骨架：MediaSource 与 Muxer' },
    { file: '02-frame-track-codec.html', title: '02 帧、轨道与编码插件' },
    { file: '03-rtsp.html', title: '03 RTSP / RTP / RTCP' },
    { file: '04-rtmp-flv.html', title: '04 RTMP 与 FLV' },
    { file: '05-http.html', title: '05 HTTP / WebSocket / HLS 拉流' },
    { file: '06-record.html', title: '06 录制：HLS、MP4、TS、fMP4' },
    { file: '07-rtp-gb28181.html', title: '07 RTP 代理与 GB28181' },
    { file: '08-player-pusher.html', title: '08 拉流、推流与代理' },
    { group: '协议栈' },
    { file: '09-webrtc.html', title: '09 WebRTC' },
    { file: '10-srt.html', title: '10 SRT' },
    { group: '对外接口' },
    { file: '11-c-api.html', title: '11 C API（mk_api）' },
    { file: '12-mediaserver.html', title: '12 MediaServer 主程序' }
  ];

  var here = decodeURIComponent(location.pathname.split('/').pop() || 'index.html');

  // ---------- 源码链接 ----------
  // 写法：<a class="src" data-path="src/Common/MediaSource.h" data-line="398"></a>
  // 链接文字留空时自动填成 "MediaSource.h:398"。
  // 打开方式可在侧边栏切换：VS Code（vscode://file/...，需要以 file:// 打开本页）或浏览器（相对路径，看纯文本）。
  var repoRoot = null;
  if (location.protocol === 'file:') {
    var m = decodeURIComponent(location.pathname).match(/^(.*)\/src\/doc\/[^/]*$/);
    if (m) repoRoot = m[1];
  }
  function srcMode() {
    var v = null;
    try { v = localStorage.getItem('zl-doc-src-mode'); } catch (e) {}
    if (v === 'vscode' && repoRoot) return 'vscode';
    if (v === 'browser') return 'browser';
    return repoRoot ? 'vscode' : 'browser';
  }
  function updateSrcLinks() {
    var mode = srcMode();
    document.querySelectorAll('a.src[data-path]').forEach(function (a) {
      var p = a.getAttribute('data-path');
      var line = a.getAttribute('data-line');
      if (!a.textContent.trim()) {
        a.textContent = p.split('/').pop() + (line ? ':' + line : '');
      }
      a.title = p + (line ? ':' + line : '');
      if (mode === 'vscode') {
        a.href = 'vscode://file' + repoRoot + '/' + p + (line ? ':' + line : '');
      } else {
        a.href = '../../' + p;
        a.target = '_blank';
      }
    });
  }

  // ---------- 侧边栏 ----------
  function buildSidebar() {
    var aside = document.createElement('aside');
    aside.className = 'sidebar';
    var html = '<a class="brand" href="index.html">zl 源码导读</a>' +
      '<div class="brand-sub">ZLMediaKit · 功能与代码实现</div>';
    var open = false;
    PAGES.forEach(function (p) {
      if (p.group) {
        if (open) html += '</ol>';
        html += '<div class="nav-group">' + p.group + '</div><ol>';
        open = true;
        return;
      }
      var cur = p.file === here;
      html += '<li class="nav-page' + (cur ? ' current' : '') + '"><a href="' + p.file + '">' + p.title + '</a>' +
        (cur ? '<ul class="toc" id="toc"></ul>' : '') + '</li>';
    });
    if (open) html += '</ol>';
    html += '<div class="settings">源码链接打开方式：<br>' +
      '<label><input type="radio" name="srcmode" value="vscode"' + (repoRoot ? '' : ' disabled') + '> VS Code</label>' +
      '<label><input type="radio" name="srcmode" value="browser"> 浏览器</label></div>';
    aside.innerHTML = html;
    document.body.insertBefore(aside, document.body.firstChild);

    var mode = srcMode();
    aside.querySelectorAll('input[name=srcmode]').forEach(function (r) {
      r.checked = r.value === mode;
      r.addEventListener('change', function () {
        try { localStorage.setItem('zl-doc-src-mode', r.value); } catch (e) {}
        updateSrcLinks();
      });
    });
  }

  // ---------- 页内目录 ----------
  function slug(text, used) {
    var s = text.trim().toLowerCase().replace(/[\s\/]+/g, '-').replace(/[^\w\u4e00-\u9fa5\-.]/g, '');
    if (!s) s = 'sec';
    var base = s, i = 2;
    while (used[s]) s = base + '-' + (i++);
    used[s] = true;
    return s;
  }
  function buildToc() {
    var toc = document.getElementById('toc');
    if (!toc) return;
    var used = {};
    document.querySelectorAll('main h2, main h3').forEach(function (h) {
      if (!h.id) h.id = slug(h.textContent, used); else used[h.id] = true;
      var li = document.createElement('li');
      li.className = h.tagName.toLowerCase();
      var a = document.createElement('a');
      a.href = '#' + h.id;
      a.textContent = h.textContent;
      li.appendChild(a);
      toc.appendChild(li);
    });
  }

  // ---------- 上一页 / 下一页 ----------
  function buildPager() {
    var main = document.querySelector('main');
    if (!main) return;
    var list = PAGES.filter(function (p) { return p.file; });
    var idx = list.findIndex(function (p) { return p.file === here; });
    if (idx < 0) return;
    var prev = list[idx - 1], next = list[idx + 1];
    var nav = document.createElement('nav');
    nav.className = 'pager';
    nav.innerHTML =
      (prev ? '<a class="prev" href="' + prev.file + '"><small>上一篇</small>' + prev.title + '</a>' : '<span></span>') +
      (next ? '<a class="next" href="' + next.file + '"><small>下一篇</small>' + next.title + '</a>' : '<span></span>');
    main.appendChild(nav);
  }

  document.addEventListener('DOMContentLoaded', function () {
    buildSidebar();
    buildToc();
    updateSrcLinks();
    buildPager();
  });
})();
