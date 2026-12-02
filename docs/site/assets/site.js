// The Dyn documentation site:
//   - 3-way theme toggle (Light / Warm "Rust" / Dark "Ayu")
//   - mdBook-style desktop sidebar collapse & mobile drawer
//   - rustdoc-style 's' / '/' / Cmd+K global search shortcut
//   - Sidebar module filter & API Quick Index semantic kind filter
//   - Copy buttons & active "On this page" tracking
// Zero dependencies; every page works without JS.
(function () {
  "use strict";
  var doc = document;
  var root = doc.documentElement;
  var base = root.getAttribute("data-root") || "";

  // 3-way theme cycle: light -> warm (Rust sepia) -> dark (Ayu).
  var themes = ["light", "warm", "dark"];
  var themeToggle = doc.querySelector(".theme");
  function currentTheme() {
    if (root.dataset.theme && themes.indexOf(root.dataset.theme) >= 0) return root.dataset.theme;
    return matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
  }
  if (themeToggle) {
    themeToggle.addEventListener("click", function () {
      var cur = currentTheme();
      var next = themes[(themes.indexOf(cur) + 1) % themes.length];
      root.dataset.theme = next;
      themeToggle.title = "Theme: " + next + " (click to cycle Light / Warm / Dark)";
      try { localStorage.setItem("dyn-theme", next); } catch (e) {}
    });
  }

  // Sidebar toggle: mobile slide-out drawer on narrow screens, mdBook-style
  // collapsible sidebar on desktop.
  var menu = doc.querySelector(".menu");
  var narrow = function () { return matchMedia("(max-width: 58rem)").matches; };
  function drawer(open) {
    doc.body.classList.toggle("nav-open", open);
    if (menu) menu.setAttribute("aria-expanded", String(open));
  }
  if (menu) {
    menu.addEventListener("click", function () {
      if (narrow()) {
        drawer(!doc.body.classList.contains("nav-open"));
      } else {
        var collapsed = doc.body.classList.toggle("side-collapsed");
        menu.setAttribute("aria-expanded", String(!collapsed));
      }
    });
  }
  doc.addEventListener("click", function (event) {
    if (doc.body.classList.contains("nav-open") && !event.target.closest(".sidebar, .menu")) drawer(false);
  });
  var current = doc.querySelector(".sidebar [aria-current=\"page\"]");
  if (current) current.scrollIntoView({ block: "center" });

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
      var done = function () {
        button.textContent = "Copied";
        button.classList.add("done");
        setTimeout(function () { button.textContent = "Copy"; button.classList.remove("done"); }, 1500);
      };
      if (navigator.clipboard) navigator.clipboard.writeText(code).then(done);
    });
    block.appendChild(button);
  });

  // On API/Vendor module pages:
  //   1. Add a one-click Copy button next to `use "..."` in the metadata table.
  //   2. Cross-link intra-module Types & Enums inside signature code blocks.
  if (doc.body.classList.contains("api-module")) {
    var importCode = doc.querySelector(".doc .table tbody td code");
    if (importCode && importCode.textContent.indexOf("use ") === 0 && navigator.clipboard) {
      var btn = doc.createElement("button");
      btn.type = "button";
      btn.className = "copy-inline";
      btn.textContent = "Copy";
      btn.addEventListener("click", function () {
        navigator.clipboard.writeText(importCode.textContent).then(function () {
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

  // "On this page" tracks the active heading (Book & Guides right TOC).
  var links = {};
  doc.querySelectorAll(".toc a").forEach(function (a) { links[a.getAttribute("href").slice(1)] = a; });
  var headings = Array.prototype.filter.call(doc.querySelectorAll(".doc h2[id], .doc h3[id]"), function (h) { return links[h.id]; });
  var active = null;
  function track() {
    var line = 105, found = headings[0];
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

  // Search over search.json: press 's', '/', or Cmd/Ctrl+K anywhere (rustdoc style).
  var input = doc.getElementById("dyn-search");
  var list = doc.getElementById("dyn-results");
  if (!input || !list) return;
  var index = null, loading = null, shown = [], selected = -1;

  function sectionOf(url) {
    if (url.indexOf("book/") === 0) return "Book";
    if (url.indexOf("guide/") === 0) return "Guide";
    if (url.indexOf("api/vendor") === 0) return "Vendor";
    return "API";
  }

  function load() {
    if (!loading) loading = fetch(base + "search.json").then(function (r) { return r.json(); }).then(function (data) {
      index = data.entries.map(function (e) {
        var page = data.pages[e[0]];
        var key = e[2].toLowerCase();
        var dot = key.lastIndexOf(".");
        var sym = dot >= 0 ? key.slice(dot + 1) : "";
        return { url: base + page[1] + (e[1] ? "#" + e[1] : ""), page: page[0], section: sectionOf(page[1]),
                 title: e[2], excerpt: e[3], key: key, sym: sym,
                 text: (e[3] + " " + page[0]).toLowerCase(), top: !e[1] };
      });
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

  function item(entry) {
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
    title.textContent = entry.title;
    a.appendChild(title);
    if (entry.excerpt) {
      var ex = doc.createElement("span");
      ex.className = "excerpt";
      ex.textContent = entry.excerpt;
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

  function render() {
    var query = input.value.trim().toLowerCase();
    list.textContent = "";
    selected = -1;
    shown = [];
    if (!query || !index) { list.hidden = !query; return; }
    var words = query.split(/\s+/);
    shown = index.map(function (e) { return [score(e, words), e]; })
      .filter(function (s) { return s[0] > 0; })
      .sort(function (a, b) { return b[0] - a[0]; })
      .slice(0, 16)
      .map(function (s) { return s[1]; });
    if (!shown.length) {
      var none = doc.createElement("li");
      none.className = "empty";
      none.textContent = "Nothing matches \u201c" + input.value.trim() + "\u201d";
      list.appendChild(none);
    }
    shown.forEach(function (e) { list.appendChild(item(e)); });
    list.hidden = false;
    if (shown.length) select(0);
  }

  input.addEventListener("focus", function () { load().then(render, function () {}); });
  input.addEventListener("input", function () {
    if (index) render(); else load().then(render, function () {
      list.textContent = "";
      var failed = doc.createElement("li");
      failed.className = "empty";
      failed.textContent = "Search needs the site served over HTTP.";
      list.appendChild(failed);
      list.hidden = false;
    });
  });
  input.addEventListener("keydown", function (event) {
    if (event.key === "ArrowDown" && shown.length) { event.preventDefault(); select((selected + 1) % shown.length); }
    else if (event.key === "ArrowUp" && shown.length) { event.preventDefault(); select((selected + shown.length - 1) % shown.length); }
    else if (event.key === "Enter" && shown[selected]) { location.href = shown[selected].url; list.hidden = true; }
    else if (event.key === "Escape") { input.value = ""; list.hidden = true; input.blur(); }
  });
  doc.addEventListener("click", function (event) { if (!event.target.closest(".search")) list.hidden = true; });
  var asked = new URLSearchParams(location.search).get("q");
  if (asked) { input.value = asked; load().then(render, function () {}); }
  doc.addEventListener("keydown", function (event) {
    var t = event.target;
    var typing = t.tagName === "INPUT" || t.tagName === "TEXTAREA" || t.isContentEditable;
    if ((!typing && !event.ctrlKey && !event.metaKey && !event.altKey && (event.key === "/" || event.key === "s" || event.key === "S")) ||
        ((event.metaKey || event.ctrlKey) && event.key.toLowerCase() === "k")) {
      event.preventDefault();
      input.focus();
      input.select();
    }
  });
})();
