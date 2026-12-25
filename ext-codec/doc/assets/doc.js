// zl ext-codec 文档 · 公共脚本：侧边导航、页内目录、源码链接、上一页/下一页
// 复制自 src/doc/assets/doc.js，改动：PAGES 换成本套页面；仓库根目录按 /ext-codec/doc/ 识别；品牌文字。
(function () {
  'use strict';

  // 所有页面在这里登记一次，侧边栏和翻页都从这里生成
  var PAGES = [
    { group: '开始' },
    { file: 'index.html', title: '总览：目录、能力矩阵与阅读路线' },
    { group: '机制' },
    { file: '01-plugin-factory.html', title: '01 插件机制与调用方' },
    { group: '各编码' },
    { file: '02-h264-h265.html', title: '02 H264 / H265' },
    { file: '03-audio.html', title: '03 音频：AAC、G711、L16、Opus、MP3、MP2A' },
    { file: '04-vp8-vp9-av1.html', title: '04 VP8 / VP9 / AV1' },
    { file: '05-jpeg-mp2v.html', title: '05 JPEG / MPEG-2 视频' },
    { group: '实践' },
    { file: '06-usage.html', title: '06 在自己的代码里用 ext-codec' },
    { file: '07-known-issues.html', title: '07 已知问题与修复状态' }
  ];

  var here = decodeURIComponent(location.pathname.split('/').pop() || 'index.html');

  // ---------- 源码链接 ----------
  // 写法：<a class="src" data-path="ext-codec/H264.cpp" data-line="444"></a>
  // data-path 一律相对仓库根目录。链接文字留空时自动填成 "H264.cpp:444"。
  // 打开方式可在侧边栏切换：VS Code（vscode://file/...，需要以 file:// 打开本页）或浏览器（相对路径，看纯文本）。
  // 本页位于 <repo>/ext-codec/doc/，浏览器模式下 ../../ 正好回到仓库根目录。
  var repoRoot = null;
  if (location.protocol === 'file:') {
    var m = decodeURIComponent(location.pathname).match(/^(.*)\/ext-codec\/doc\/[^/]*$/);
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
    var html = '<a class="brand" href="index.html">zl ext-codec 导读</a>' +
      '<div class="brand-sub">编码插件库 · 用法与实现<br><a href="../../src/doc/index.html">← zl 源码导读（src/doc）</a></div>';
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
