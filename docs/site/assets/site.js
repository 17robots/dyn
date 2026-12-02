// The Dyn documentation site: theme toggle, navigation drawer, copy buttons,
// the current section in "On this page", and search over search.json.
// No dependencies; every page works without it.
(function () {
  "use strict";
  var doc = document;
  var root = doc.documentElement;
  var base = root.getAttribute("data-root") || "";

  // Theme: the system's until the reader picks one.
  var toggle = doc.querySelector(".theme");
  if (toggle) toggle.addEventListener("click", function () {
    var dark = root.dataset.theme ? root.dataset.theme === "dark" : matchMedia("(prefers-color-scheme: dark)").matches;
    root.dataset.theme = dark ? "light" : "dark";
    try { localStorage.setItem("dyn-theme", root.dataset.theme); } catch (e) {}
  });

  // The navigation drawer on narrow screens.
  var menu = doc.querySelector(".menu");
  function drawer(open) {
    doc.body.classList.toggle("nav-open", open);
    if (menu) menu.setAttribute("aria-expanded", String(open));
  }
  if (menu) menu.addEventListener("click", function () { drawer(!doc.body.classList.contains("nav-open")); });
  doc.addEventListener("click", function (event) {
    if (doc.body.classList.contains("nav-open") && !event.target.closest(".sidebar, .menu")) drawer(false);
  });
  var current = doc.querySelector(".sidebar [aria-current]");
  if (current) current.scrollIntoView({ block: "center" });

  // Sidebar quick filter: matches whitespace-separated words against the group
  // title and each item label, opening matching groups and restoring defaults
  // when cleared.
  var sideFilter = doc.getElementById("dyn-side-filter");
  if (sideFilter) {
    var groups = Array.prototype.slice.call(doc.querySelectorAll(".sidebar .nav-group"));
    var applyFilter = function () {
      var query = sideFilter.value.trim().toLowerCase();
      var words = query ? query.split(/\s+/) : [];
      groups.forEach(function (group) {
        var titleEl = group.querySelector("summary span");
        var groupName = titleEl ? titleEl.textContent.toLowerCase() : "";
        var items = group.querySelectorAll("li");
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
          group.hidden = false;
          group.open = group.getAttribute("data-default-open") === "1";
        } else {
          group.hidden = matches === 0;
          if (matches > 0) group.open = true;
        }
      });
    };
    sideFilter.addEventListener("input", applyFilter);
    sideFilter.addEventListener("keydown", function (event) {
      if (event.key === "Escape") {
        sideFilter.value = "";
        applyFilter();
        sideFilter.blur();
      }
    });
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

  // "On this page" follows the heading at the top of the screen.
  var links = {};
  doc.querySelectorAll(".toc a").forEach(function (a) { links[a.getAttribute("href").slice(1)] = a; });
  var headings = Array.prototype.filter.call(doc.querySelectorAll(".doc h2[id], .doc h3[id]"), function (h) { return links[h.id]; });
  var active = null;
  function track() {
    var line = 100, found = headings[0];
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

  // Search: search.json is loaded on first use. Every word must match the
  // title, the excerpt or the page name; titles weigh most.
  var input = doc.getElementById("dyn-search");
  var list = doc.getElementById("dyn-results");
  if (!input || !list) return;
  var index = null, loading = null, shown = [], selected = -1;

  function load() {
    if (!loading) loading = fetch(base + "search.json").then(function (r) { return r.json(); }).then(function (data) {
      index = data.entries.map(function (e) {
        var page = data.pages[e[0]];
        return { url: base + page[1] + (e[1] ? "#" + e[1] : ""), page: page[0], title: e[2], excerpt: e[3],
                 key: e[2].toLowerCase(), text: (e[3] + " " + page[0]).toLowerCase(), top: !e[1] };
      });
    });
    return loading;
  }

  function score(entry, words) {
    var total = 0;
    for (var i = 0; i < words.length; i++) {
      var w = words[i], at = entry.key.indexOf(w);
      if (at === 0) total += entry.key.length === w.length ? 100 : 40;
      else if (at > 0) total += /[\s.\/_-]/.test(entry.key[at - 1]) ? 30 : 15;
      else if (entry.text.indexOf(w) >= 0) total += 4;
      else return 0;
    }
    return total + (entry.top ? 8 : 0) - entry.key.length / 50;
  }

  function item(entry) {
    var li = doc.createElement("li"), a = doc.createElement("a");
    li.setAttribute("role", "option");
    a.href = entry.url;
    [["where", entry.page], ["title", entry.title], ["excerpt", entry.excerpt]].forEach(function (part) {
      if (!part[1] || (part[0] === "where" && part[1] === entry.title)) return;
      var span = doc.createElement("span");
      span.className = part[0];
      span.textContent = part[1];
      a.appendChild(span);
    });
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
      .slice(0, 12)
      .map(function (s) { return s[1]; });
    if (!shown.length) {
      var none = doc.createElement("li");
      none.className = "empty";
      none.textContent = "Nothing matches “" + input.value.trim() + "”";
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
  // ?q=words opens the page with that search shown: a link to a search.
  var asked = new URLSearchParams(location.search).get("q");
  if (asked) { input.value = asked; load().then(render, function () {}); }
  doc.addEventListener("keydown", function (event) {
    var t = event.target;
    if (event.key === "/" && !event.ctrlKey && !event.metaKey && t.tagName !== "INPUT" && t.tagName !== "TEXTAREA") {
      event.preventDefault();
      input.focus();
    }
  });
})();
