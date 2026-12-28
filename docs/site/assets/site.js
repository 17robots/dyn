// The Dyn documentation site:
//   - 3-way theme toggle (Light / Warm / Dark) with active state indicator
//   - Persistent mdBook-style desktop sidebar collapse & mobile drawer
//   - Reading progress bar & keyboard prev/next chapter navigation
//   - Enhanced global search with section filter tabs & match highlighting
//   - Sidebar module filter & API Quick Index semantic kind filter
//   - Copy buttons (code blocks, inline imports, hero install) & active TOC tracking
// Zero dependencies; every page works without JS.
(function () {
  "use strict";
  var doc = document;
  var root = doc.documentElement;
  var base = root.getAttribute("data-root") || "";

  function copyText(str, onDone) {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(str).then(onDone, function () {});
      return;
    }
    try {
      var ta = doc.createElement("textarea");
      ta.value = str;
      ta.style.position = "fixed";
      ta.style.opacity = "0";
      doc.body.appendChild(ta);
      ta.select();
      doc.execCommand("copy");
      doc.body.removeChild(ta);
      onDone();
    } catch (e) {}
  }

  // 3-way theme cycle: light -> warm -> dark.
  var themes = ["light", "warm", "dark"];
  var themeLabels = { light: "Light", warm: "Warm", dark: "Dark" };
  var themeToggle = doc.querySelector(".theme");
  function currentTheme() {
    if (root.dataset.theme && themes.indexOf(root.dataset.theme) >= 0) return root.dataset.theme;
    return matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
  }
  function syncThemeButton() {
    if (!themeToggle) return;
    var cur = currentTheme();
    themeToggle.dataset.activeTheme = cur;
    themeToggle.title = "Theme: " + themeLabels[cur] + " (click to cycle Light / Warm / Dark)";
    themeToggle.setAttribute("aria-label", "Color theme: " + themeLabels[cur] + ". Click to switch.");
  }
  if (themeToggle) {
    syncThemeButton();
    themeToggle.addEventListener("click", function () {
      var cur = currentTheme();
      var next = themes[(themes.indexOf(cur) + 1) % themes.length];
      root.dataset.theme = next;
      syncThemeButton();
      try { localStorage.setItem("dyn-theme", next); } catch (e) {}
    });
  }

  // Sidebar toggle: mobile slide-out drawer on narrow screens, persistent
  // mdBook-style collapsible sidebar on desktop.
  var menu = doc.querySelector(".menu");
  var narrow = function () { return matchMedia("(max-width: 58rem)").matches; };
  function drawer(open) {
    doc.body.classList.toggle("nav-open", open);
    if (menu) menu.setAttribute("aria-expanded", String(open));
  }
  if (menu) {
    if (!narrow() && root.classList.contains("side-collapsed")) {
      menu.setAttribute("aria-expanded", "false");
    }
    menu.addEventListener("click", function () {
      if (narrow()) {
        drawer(!doc.body.classList.contains("nav-open"));
      } else {
        var collapsed = root.classList.toggle("side-collapsed");
        menu.setAttribute("aria-expanded", String(!collapsed));
        try { localStorage.setItem("dyn-side", collapsed ? "1" : "0"); } catch (e) {}
      }
    });
  }
  doc.addEventListener("click", function (event) {
    if (doc.body.classList.contains("nav-open") && !event.target.closest(".sidebar, .menu")) drawer(false);
  });
  var current = doc.querySelector(".sidebar [aria-current=\"page\"]");
  if (current) current.scrollIntoView({ block: "center" });

  // Reading progress bar on Book & Guide pages.
  var progressBar = doc.getElementById("dyn-progress");
  if (progressBar) {
    var progScheduled = false;
    var updateProgress = function () {
      progScheduled = false;
      var max = doc.documentElement.scrollHeight - window.innerHeight;
      var ratio = max > 0 ? Math.min(1, Math.max(0, window.scrollY / max)) : 0;
      progressBar.style.transform = "scaleX(" + ratio.toFixed(4) + ")";
    };
    addEventListener("scroll", function () {
      if (!progScheduled) { progScheduled = true; requestAnimationFrame(updateProgress); }
    }, { passive: true });
    addEventListener("resize", updateProgress, { passive: true });
    updateProgress();
  }

  // Hero install command copy buttons.
  doc.querySelectorAll(".install-copy").forEach(function (btn) {
    btn.addEventListener("click", function () {
      var target = doc.getElementById(btn.getAttribute("data-copy-target"));
      if (!target) return;
      copyText(target.textContent.trim(), function () {
        btn.textContent = "Copied";
        btn.classList.add("done");
        setTimeout(function () { btn.textContent = "Copy"; btn.classList.remove("done"); }, 1500);
      });
    });
  });

  // Sidebar quick filter (API and Vendor tabs).
  var sideFilter = doc.getElementById("dyn-side-filter");
  if (sideFilter) {
    var containers = Array.prototype.slice.call(doc.querySelectorAll(".sidebar .nav-group, .sidebar .nav-section"));
    var applySideFilter = function () {
      var query = sideFilter.value.trim().toLowerCase();
      var words = query ? query.split(/\s+/) : [];
      containers.forEach(function (box) {
        var titleEl = box.querySelector(".group span");
        var groupName = titleEl ? titleEl.textContent.toLowerCase() : "";
        var items = box.querySelectorAll("li");
        var matches = 0;
        items.forEach(function (li) {
          if (!words.length) {
            li.hidden = false;
            matches += 1;
            return;
          }
          var hay = groupName + " " + li.textContent.toLowerCase();
          var ok = words.every(function (w) { return hay.indexOf(w) >= 0; });
          li.hidden = !ok;
          if (ok) matches += 1;
        });
        if (!words.length) {
          box.hidden = false;
          if (box.tagName === "DETAILS") box.open = box.getAttribute("data-default-open") === "1";
        } else {
          box.hidden = matches === 0;
          if (box.tagName === "DETAILS" && matches > 0) box.open = true;
        }
      });
    };
    sideFilter.addEventListener("input", applySideFilter);
    sideFilter.addEventListener("keydown", function (event) {
      if (event.key === "Escape") {
        sideFilter.value = "";
        applySideFilter();
        sideFilter.blur();
      }
    });
  }

  // API module Quick Index: tag every row with data-kind for rustdoc semantic
  // coloring, and add kind pills + instant symbol search on larger modules.
  var quickHeading = doc.getElementById("quick-index");
  if (quickHeading && quickHeading.nextElementSibling && quickHeading.nextElementSibling.classList.contains("table")) {
    var tableWrap = quickHeading.nextElementSibling;
    var rows = Array.prototype.slice.call(tableWrap.querySelectorAll("tbody tr"));
    var kinds = [];
    var seen = {};
    rows.forEach(function (tr) {
      var first = tr.querySelector("td");
      var k = first ? first.textContent.trim().toLowerCase() : "";
      tr.dataset.kind = k;
      if (k && !seen[k]) { seen[k] = true; kinds.push(k); }
    });
    if (rows.length >= 6) {
      var bar = doc.createElement("div");
      bar.className = "api-filter";
      var activeKind = "all";
      var buttons = [];
      var addPill = function (key, label) {
        var b = doc.createElement("button");
        b.type = "button";
        b.textContent = label;
        if (key === "all") b.className = "active";
        b.addEventListener("click", function () {
          activeKind = key;
          buttons.forEach(function (x) { x.classList.toggle("active", x === b); });
          filterRows();
        });
        buttons.push(b);
        bar.appendChild(b);
      };
      addPill("all", "all (" + rows.length + ")");
      if (kinds.length > 1) {
        kinds.forEach(function (k) {
          var n = rows.filter(function (r) { return r.dataset.kind === k; }).length;
          addPill(k, k + " (" + n + ")");
        });
      }
      var symInput = doc.createElement("input");
      symInput.type = "search";
      symInput.placeholder = "Filter symbols...";
      symInput.setAttribute("aria-label", "Filter symbols in quick index");
      bar.appendChild(symInput);

      var filterRows = function () {
        var q = symInput.value.trim().toLowerCase();
        rows.forEach(function (tr) {
          var kindOk = activeKind === "all" || tr.dataset.kind === activeKind;
          var textOk = !q || tr.textContent.toLowerCase().indexOf(q) >= 0;
          tr.hidden = !(kindOk && textOk);
        });
      };
      symInput.addEventListener("input", filterRows);
      symInput.addEventListener("keydown", function (event) {
        if (event.key === "Escape") { symInput.value = ""; filterRows(); symInput.blur(); }
      });
      tableWrap.parentNode.insertBefore(bar, tableWrap);
    }
  }

  // Copy buttons on code blocks.
  doc.querySelectorAll(".code").forEach(function (block) {
    var button = doc.createElement("button");
    button.type = "button";
    button.className = "copy";
    button.textContent = "Copy";
    button.addEventListener("click", function () {
      var code = block.querySelector("code").textContent;
      copyText(code, function () {
        button.textContent = "Copied";
        button.classList.add("done");
        setTimeout(function () { button.textContent = "Copy"; button.classList.remove("done"); }, 1500);
      });
    });
    block.appendChild(button);
  });

  // On API/Vendor module pages:
  //   1. Add a one-click Copy button next to `use "..."` in the metadata table.
  //   2. Cross-link intra-module Types & Enums inside signature code blocks.
  if (doc.body.classList.contains("api-module")) {
    var importCode = doc.querySelector(".doc .table tbody td code");
    if (importCode && importCode.textContent.indexOf("use ") === 0) {
      var btn = doc.createElement("button");
      btn.type = "button";
      btn.className = "copy-inline";
      btn.textContent = "Copy";
      btn.addEventListener("click", function () {
        copyText(importCode.textContent, function () {
          btn.textContent = "Copied";
          btn.classList.add("done");
          setTimeout(function () { btn.textContent = "Copy"; btn.classList.remove("done"); }, 1400);
        });
      });
      importCode.parentNode.appendChild(btn);
    }

    var localTypes = {};
    var section = "";
    Array.prototype.forEach.call(doc.querySelectorAll(".doc h3[id], .doc h4[id]"), function (el) {
      if (el.tagName === "H3") {
        section = el.id;
      } else if ((section === "types" || section === "enums") && el.id) {
        var nameEl = el.querySelector("code");
        var name = nameEl ? nameEl.textContent.trim() : "";
        if (name && !localTypes[name]) localTypes[name] = "#" + el.id;
      }
    });
    if (Object.keys(localTypes).length) {
      doc.querySelectorAll(".doc h4 + .code span.t").forEach(function (span) {
        var href = localTypes[span.textContent];
        if (!href) return;
        var a = doc.createElement("a");
        a.className = "sig-link";
        a.href = href;
        a.textContent = span.textContent;
        span.textContent = "";
        span.appendChild(a);
      });
    }
  }

  // Active heading tracking for BOTH Book/Guides right TOC (.toc) and API sidebar TOC (.side-toc).
  var links = {};
  doc.querySelectorAll(".toc a, .side-toc a").forEach(function (a) {
    var href = a.getAttribute("href");
    if (href && href.charAt(0) === "#") links[href.slice(1)] = a;
  });
  var headings = Array.prototype.filter.call(doc.querySelectorAll(".doc h2[id], .doc h3[id]"), function (h) { return links[h.id]; });
  var active = null;
  function track() {
    var line = 108, found = headings[0];
    for (var i = 0; i < headings.length; i++) {
      if (headings[i].getBoundingClientRect().top < line) found = headings[i]; else break;
    }
    var link = found && links[found.id];
    if (link === active) return;
    if (active) active.classList.remove("active");
    if (link) link.classList.add("active");
    active = link;
  }
  if (headings.length) {
    addEventListener("scroll", track, { passive: true });
    track();
  }

  // Adapt shortcut key hint for non-macOS platforms.
  var kbdHint = doc.querySelector(".search-kbd");
  if (kbdHint && navigator.platform && !/Mac|iPhone|iPad/i.test(navigator.platform)) {
    kbdHint.textContent = "Ctrl K";
  }

  // Command palette search over search.json: press 's', '/', or Cmd/Ctrl+K anywhere.
  var openBtn = doc.getElementById("dyn-search-open");
  var closeBtn = doc.getElementById("dyn-search-close");
  var input = doc.getElementById("dyn-search");
  var panel = doc.getElementById("dyn-panel");
  var tabsEl = doc.getElementById("dyn-search-tabs");
  var list = doc.getElementById("dyn-results");
  var footEl = doc.getElementById("dyn-search-foot");
  if (!input || !panel || !list) return;
  var index = null, loading = null, shown = [], selected = -1, activeTab = "All";
  var tabNames = ["All", "Book", "Guide", "API", "Vendor"];
  var lastFocused = null;

  function sectionOf(url) {
    if (url.indexOf("book/") === 0) return "Book";
    if (url.indexOf("guide/") === 0) return "Guide";
    if (url.indexOf("api/vendor") === 0) return "Vendor";
    return "API";
  }

  function load() {
    if (!loading) loading = fetch(base + "search.json").then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (data) {
      index = data.entries.map(function (e) {
        var page = data.pages[e[0]];
        var key = e[2].toLowerCase();
        var dot = key.lastIndexOf(".");
        var sym = dot >= 0 ? key.slice(dot + 1) : "";
        return { url: base + page[1] + (e[1] ? "#" + e[1] : ""), page: page[0], section: sectionOf(page[1]),
                 title: e[2], excerpt: e[3], key: key, sym: sym,
                 text: (e[3] + " " + page[0]).toLowerCase(), top: !e[1] };
      });
    }, function (err) {
      loading = null;
      throw err;
    });
    return loading;
  }

  function score(entry, words) {
    var total = 0;
    for (var i = 0; i < words.length; i++) {
      var w = words[i];
      if (entry.sym && entry.sym === w) total += 115;
      else if (entry.sym && entry.sym.indexOf(w) === 0) total += 55;
      else {
        var at = entry.key.indexOf(w);
        if (at === 0) total += entry.key.length === w.length ? 105 : 42;
        else if (at > 0) total += /[\s.\/_-]/.test(entry.key[at - 1]) ? 34 : 16;
        else if (entry.text.indexOf(w) >= 0) total += 4;
        else return 0;
      }
    }
    if (entry.section === "API" || entry.section === "Vendor") total += 4;
    return total + (entry.top ? 8 : 0) - entry.key.length / 60;
  }

  function appendHighlighted(container, rawText, words) {
    if (!words.length || !rawText) { container.textContent = rawText; return; }
    var lower = rawText.toLowerCase();
    var pos = 0;
    while (pos < rawText.length) {
      var bestAt = -1, bestLen = 0;
      for (var i = 0; i < words.length; i++) {
        var w = words[i];
        if (!w) continue;
        var at = lower.indexOf(w, pos);
        if (at >= 0 && (bestAt < 0 || at < bestAt || (at === bestAt && w.length > bestLen))) {
          bestAt = at;
          bestLen = w.length;
        }
      }
      if (bestAt < 0) {
        container.appendChild(doc.createTextNode(rawText.slice(pos)));
        break;
      }
      if (bestAt > pos) container.appendChild(doc.createTextNode(rawText.slice(pos, bestAt)));
      var mark = doc.createElement("mark");
      mark.textContent = rawText.slice(bestAt, bestAt + bestLen);
      container.appendChild(mark);
      pos = bestAt + bestLen;
    }
  }

  function item(entry, words) {
    var li = doc.createElement("li"), a = doc.createElement("a");
    li.setAttribute("role", "option");
    a.href = entry.url;
    var where = doc.createElement("span");
    where.className = "where";
    var pageSpan = doc.createElement("span");
    pageSpan.textContent = entry.page === entry.title ? entry.section : entry.page;
    var badge = doc.createElement("span");
    badge.className = "badge badge-" + entry.section.toLowerCase();
    badge.textContent = entry.section;
    where.appendChild(pageSpan);
    where.appendChild(badge);
    a.appendChild(where);
    var title = doc.createElement("span");
    title.className = "title";
    appendHighlighted(title, entry.title, words);
    a.appendChild(title);
    if (entry.excerpt) {
      var ex = doc.createElement("span");
      ex.className = "excerpt";
      appendHighlighted(ex, entry.excerpt, words);
      a.appendChild(ex);
    }
    li.appendChild(a);
    return li;
  }

  function select(i) {
    if (selected >= 0 && list.children[selected]) list.children[selected].removeAttribute("aria-selected");
    selected = i;
    var li = list.children[i];
    if (li) { li.setAttribute("aria-selected", "true"); li.scrollIntoView({ block: "nearest" }); }
  }

  function renderTabs(counts) {
    if (!tabsEl) return;
    tabsEl.textContent = "";
    tabNames.forEach(function (name) {
      var n = counts[name] || 0;
      if (name !== "All" && n === 0) return;
      var b = doc.createElement("button");
      b.type = "button";
      b.setAttribute("role", "tab");
      b.setAttribute("aria-selected", String(activeTab === name));
      if (activeTab === name) b.className = "active";
      b.textContent = name + " (" + n + ")";
      b.addEventListener("mousedown", function (e) { e.preventDefault(); });
      b.addEventListener("click", function () {
        activeTab = name;
        render();
        input.focus();
      });
      tabsEl.appendChild(b);
    });
  }

  function render() {
    var query = input.value.trim().toLowerCase();
    list.textContent = "";
    selected = -1;
    shown = [];
    if (!index) return;
    if (!query) {
      var topPages = index.filter(function (e) { return e.top; });
      var topCounts = { All: topPages.length, Book: 0, Guide: 0, API: 0, Vendor: 0 };
      topPages.forEach(function (e) { topCounts[e.section] = (topCounts[e.section] || 0) + 1; });
      if (activeTab !== "All" && !topCounts[activeTab]) activeTab = "All";
      renderTabs(topCounts);
      shown = topPages
        .filter(function (e) { return activeTab === "All" || e.section === activeTab; })
        .slice(0, 14);
      shown.forEach(function (e) { list.appendChild(item(e, [])); });
      if (footEl) footEl.setAttribute("data-count", shown.length + (shown.length === 1 ? " page" : " pages"));
      if (shown.length) select(0);
      return;
    }
    var words = query.split(/\s+/);
    var matched = [];
    var counts = { All: 0, Book: 0, Guide: 0, API: 0, Vendor: 0 };
    for (var i = 0; i < index.length; i++) {
      var s = score(index[i], words);
      if (s > 0) {
        matched.push([s, index[i]]);
        counts.All += 1;
        counts[index[i].section] = (counts[index[i].section] || 0) + 1;
      }
    }
    if (activeTab !== "All" && !counts[activeTab]) activeTab = "All";
    renderTabs(counts);
    shown = matched
      .filter(function (pair) { return activeTab === "All" || pair[1].section === activeTab; })
      .sort(function (a, b) { return b[0] - a[0]; })
      .slice(0, 18)
      .map(function (pair) { return pair[1]; });
    if (!shown.length) {
      var none = doc.createElement("li");
      none.className = "empty";
      none.textContent = "Nothing matches \u201c" + input.value.trim() + "\u201d";
      list.appendChild(none);
    }
    shown.forEach(function (e) { list.appendChild(item(e, words)); });
    if (footEl) {
      var total = counts[activeTab] || 0;
      footEl.setAttribute("data-count", total + (total === 1 ? " match" : " matches"));
    }
    if (shown.length) select(0);
  }

  function showLoadError() {
    list.textContent = "";
    if (tabsEl) tabsEl.textContent = "";
    var failed = doc.createElement("li");
    failed.className = "empty";
    failed.textContent = "Search requires serving the site over HTTP.";
    list.appendChild(failed);
  }

  function openSearch() {
    if (!panel.hidden) { input.focus(); input.select(); return; }
    lastFocused = doc.activeElement;
    panel.hidden = false;
    doc.body.classList.add("search-open");
    input.focus();
    input.select();
    load().then(render, showLoadError);
  }

  function closeSearch() {
    if (panel.hidden) return;
    panel.hidden = true;
    doc.body.classList.remove("search-open");
    input.blur();
    if (lastFocused && typeof lastFocused.focus === "function") lastFocused.focus();
  }

  if (openBtn) openBtn.addEventListener("click", openSearch);
  if (closeBtn) closeBtn.addEventListener("click", closeSearch);
  panel.addEventListener("click", function (event) {
    if (event.target === panel) { closeSearch(); return; }
    if (event.target.closest("#dyn-results a")) closeSearch();
  });

  input.addEventListener("input", function () {
    activeTab = "All";
    if (index) render(); else load().then(render, showLoadError);
  });
  panel.addEventListener("keydown", function (event) {
    if (event.key === "Tab") {
      var focusables = panel.querySelectorAll("input, button:not([disabled]), a[href]");
      if (focusables.length) {
        var first = focusables[0], last = focusables[focusables.length - 1];
        if (event.shiftKey && doc.activeElement === first) { event.preventDefault(); last.focus(); }
        else if (!event.shiftKey && doc.activeElement === last) { event.preventDefault(); first.focus(); }
      }
      return;
    }
    if (event.key === "ArrowDown" && shown.length) { event.preventDefault(); select((selected + 1) % shown.length); }
    else if (event.key === "ArrowUp" && shown.length) { event.preventDefault(); select((selected + shown.length - 1) % shown.length); }
    else if (event.key === "Enter" && doc.activeElement === input && shown[selected]) { event.preventDefault(); location.href = shown[selected].url; closeSearch(); }
    else if (event.key === "Escape") { event.preventDefault(); closeSearch(); }
  });

  var asked = new URLSearchParams(location.search).get("q");
  if (asked) { input.value = asked; openSearch(); }

  // Global keyboard shortcuts: '/' or 's' or Cmd/Ctrl+K for search,
  // ArrowLeft/ArrowRight for prev/next chapter, Escape to close modal or mobile drawer.
  doc.addEventListener("keydown", function (event) {
    if (event.key === "Escape" && !panel.hidden) {
      event.preventDefault();
      closeSearch();
      return;
    }
    if (event.key === "Escape" && doc.body.classList.contains("nav-open")) {
      drawer(false);
      return;
    }
    var t = event.target;
    var typing = t.tagName === "INPUT" || t.tagName === "TEXTAREA" || t.isContentEditable;
    if ((!typing && !event.ctrlKey && !event.metaKey && !event.altKey && (event.key === "/" || event.key === "s" || event.key === "S")) ||
        ((event.metaKey || event.ctrlKey) && event.key.toLowerCase() === "k")) {
      event.preventDefault();
      openSearch();
      return;
    }
    if (!typing && !event.ctrlKey && !event.metaKey && !event.altKey && !event.shiftKey && panel.hidden) {
      if (event.key === "ArrowLeft") {
        var prev = doc.querySelector(".pager .previous");
        if (prev) location.href = prev.href;
      } else if (event.key === "ArrowRight") {
        var next = doc.querySelector(".pager .next");
        if (next) location.href = next.href;
      }
    }
  });
})();
