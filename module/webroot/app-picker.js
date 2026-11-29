"use strict";

(() => {
  const packagePattern = /^(?:android|[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)$/;
  const maxPackages = 8192;
  const maxBridgeResult = 4 * 1024 * 1024;
  const batchSize = 64;
  const pageSize = 60;

  function isPackageName(name) {
    return typeof name === "string" && name.length <= 255 && packagePattern.test(name);
  }

  function readArray(value) {
    if (typeof value === "string") {
      if (value.length > maxBridgeResult) throw new Error("Package response is too large");
      value = JSON.parse(value);
    }
    if (!Array.isArray(value) || value.length > maxPackages * 4) {
      throw new Error("Invalid package response");
    }
    return value;
  }

  function packageBridge() {
    const bridge = window.ksu;
    try {
      const pm = typeof bridge?.pm === "function" ? bridge.pm() : null;
      if (typeof pm?.listPackages === "function") return pm;
    } catch {
      // Older KernelSU versions expose the package helpers on the main bridge.
    }
    if (typeof bridge?.listPackages === "function") return bridge;
    throw new Error("KernelSU package helpers are unavailable");
  }

  const nextTurn = () => new Promise(resolve => setTimeout(resolve, 0));

  async function readInstalledApps(isCurrent) {
    await nextTurn();
    if (!isCurrent()) return;

    const bridge = packageBridge();
    const packages = [...new Set(readArray(bridge.listPackages("all")).filter(isPackageName))];
    if (packages.length > maxPackages) throw new Error("Too many packages");

    const systemPackages = new Set();
    try {
      for (const name of readArray(bridge.listPackages("system"))) {
        if (isPackageName(name)) systemPackages.add(name);
      }
    } catch {
      // System package queries are optional hints for whitelist rule badges.
    }

    const labels = new Map();
    if (typeof bridge.getPackagesInfo === "function") {
      for (let offset = 0; offset < packages.length; offset += batchSize) {
        if (!isCurrent()) return;
        const batch = packages.slice(offset, offset + batchSize);
        const requested = new Set(batch);
        try {
          for (const info of readArray(bridge.getPackagesInfo(JSON.stringify(batch)))) {
            if (requested.has(info?.packageName) && typeof info.appLabel === "string") {
              const label = info.appLabel.trim().slice(0, 200);
              if (label && !labels.has(info.packageName)) labels.set(info.packageName, label);
            }
          }
        } catch {
          // Package names remain available when the manager can't provide labels.
          break;
        }
        await nextTurn();
      }
    }

    const collator = new Intl.Collator(undefined, { numeric: true, sensitivity: "base" });
    return packages
      .map(name => ({
        name,
        label: labels.get(name) || name,
        installed: true,
        isSystem: systemPackages.has(name),
      }))
      .sort((a, b) => collator.compare(a.label, b.label) || collator.compare(a.name, b.name));
  }

  function matchesPresetRule(app, preset) {
    if (!preset || preset.mode !== "include" || !Array.isArray(preset.rules) || !preset.rules.length) {
      return false;
    }
    if (preset.rules.includes("xiaomi") && app.name.startsWith("com.xiaomi.")) return true;
    if (preset.rules.includes("miui") && app.name.startsWith("com.miui.")) return true;
    return preset.rules.includes("system") && Boolean(app.isSystem);
  }

  function element(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text) node.textContent = text;
    return node;
  }

  function pickerButton(label, secondary = false) {
    const button = element("button", secondary ? "secondary" : "", label);
    button.type = "button";
    return button;
  }

  function appIcon(app) {
    const icon = element("span", "app-picker-icon");
    icon.setAttribute("aria-hidden", "true");
    const placeholder = element("span", "", String.fromCodePoint(app.label.codePointAt(0)));
    icon.append(placeholder);
    if (app.installed) {
      const image = element("img");
      image.alt = "";
      image.loading = "lazy";
      image.decoding = "async";
      image.addEventListener("load", () => { placeholder.hidden = true; }, { once: true });
      image.addEventListener("error", () => image.remove(), { once: true });
      // The bridge only receives a validated package name, never a URL from package data.
      image.src = `ksu://icon/${encodeURIComponent(app.name)}`;
      icon.append(image);
    }
    return icon;
  }

  window.createAppPicker = (button, getEditor, getPresetRules) => {
    const dialog = element("dialog", "app-picker");
    const heading = element("h2", "", "选择应用");
    heading.id = "app-picker-heading";
    heading.tabIndex = -1;
    heading.setAttribute("autofocus", "");
    dialog.setAttribute("aria-labelledby", heading.id);

    const toolbar = element("header", "sheet-header");
    const cancel = pickerButton("", true);
    cancel.classList.add("close-button");
    cancel.setAttribute("aria-label", "取消");
    toolbar.append(heading, cancel);

    const searchBox = element("div", "app-picker-search-box");
    const searchIcon = element("span", "app-picker-search-icon");
    searchIcon.setAttribute("aria-hidden", "true");
    const search = element("input", "app-picker-search");
    search.type = "search";
    search.autocapitalize = "none";
    search.autocomplete = "off";
    search.spellcheck = false;
    search.placeholder = "搜索应用名或包名";
    search.setAttribute("aria-label", search.placeholder);
    searchBox.append(searchIcon, search);

    const message = element("p", "app-picker-message");
    message.setAttribute("role", "status");
    const list = element("div", "app-picker-list");
    const group = element("div", "group");
    group.setAttribute("role", "group");
    group.setAttribute("aria-label", "应用列表");
    const more = pickerButton("显示更多", true);
    more.classList.add("app-picker-more");
    more.hidden = true;
    list.append(message, group, more);

    const footer = element("div", "app-picker-footer");
    const count = element("span", "app-picker-count");
    count.setAttribute("aria-live", "polite");
    const apply = pickerButton("确定");
    footer.append(count, apply);
    dialog.append(toolbar, searchBox, list, footer);
    document.body.append(dialog);

    let current;
    let installedCache = null;

    function updateCount() {
      count.textContent = `已选 ${current.selected.size - current.hiddenSelectionCount} 项`;
    }

    function appSubtitle(app) {
      if (!app.installed) {
        return app.coveredByRule ? "未安装 · 规则已覆盖" : "未安装";
      }
      if (app.label !== app.name) {
        return app.coveredByRule ? `${app.name} · 规则已覆盖` : app.name;
      }
      return app.coveredByRule ? "规则已覆盖" : "";
    }

    function appendRows() {
      const end = Math.min(current.visible + pageSize, current.matches.length);
      const rows = document.createDocumentFragment();
      for (const app of current.matches.slice(current.visible, end)) {
        const row = element("label", "app-picker-row");
        const details = element("span", "app-picker-details");
        details.append(element("span", "app-picker-label", app.label));
        const subtitle = appSubtitle(app);
        if (subtitle) {
          details.append(element("span", "app-picker-package", subtitle));
        }

        const checkbox = element("input");
        checkbox.type = "checkbox";
        checkbox.checked = current.selected.has(app.name);
        checkbox.addEventListener("change", () => {
          if (checkbox.checked) current.selected.add(app.name);
          else current.selected.delete(app.name);
          updateCount();
        });
        row.append(appIcon(app), details, checkbox);
        rows.append(row);
      }
      group.append(rows);
      current.visible = end;
      more.hidden = end >= current.matches.length;
    }

    function filterRows() {
      const query = search.value.trim().toLowerCase();
      current.matches = current.apps.filter(app =>
        app.name.toLowerCase().includes(query) || app.label.toLowerCase().includes(query) ||
        (!app.installed && "未安装".includes(query)) ||
        (app.coveredByRule && "规则已覆盖".includes(query)));
      current.visible = 0;
      group.replaceChildren();
      list.scrollTop = 0;
      message.textContent = current.matches.length ? "" : "没有匹配的应用";
      message.hidden = current.matches.length > 0;
      appendRows();
    }

    button.addEventListener("click", async () => {
      const editor = getEditor();
      if (!editor || editor.disabled || dialog.open) return;
      const entries = editor.value.split("\n").map(name => name.trim()).filter(Boolean);
      const selected = new Set(entries);
      let hiddenSelectionCount = 0;
      // Keep hidden draft lines so confirming the picker preserves manual input.
      for (const name of selected) {
        if (!isPackageName(name)) hiddenSelectionCount++;
      }
      const preset = typeof getPresetRules === "function" ? getPresetRules() : null;
      const opening = { editor, selected, hiddenSelectionCount, apps: null, visible: 0 };
      current = opening;
      search.value = "";
      search.disabled = true;
      apply.disabled = true;
      message.hidden = false;
      message.textContent = "正在读取应用…";
      more.hidden = true;
      group.replaceChildren();
      updateCount();
      dialog.showModal();

      try {
        const stillOpen = () => current === opening && dialog.open;
        let installed = installedCache;
        if (!installed) {
          installed = await readInstalledApps(stillOpen);
          if (!stillOpen()) return;
          installedCache = installed;
        }
        const installedNames = new Set(installed.map(app => app.name));
        const selectedInstalled = [];
        const unselectedInstalled = [];
        for (const app of installed) {
          const item = { ...app, coveredByRule: matchesPresetRule(app, preset) };
          if (opening.selected.has(app.name)) selectedInstalled.push(item);
          else unselectedInstalled.push(item);
        }
        const uninstalled = [...opening.selected]
          .filter(name => isPackageName(name) && !installedNames.has(name))
          .sort()
          .map(name => {
            const item = { name, label: name, installed: false, isSystem: false };
            return { ...item, coveredByRule: matchesPresetRule(item, preset) };
          });
        opening.apps = [...selectedInstalled, ...uninstalled, ...unselectedInstalled];
        search.disabled = false;
        apply.disabled = false;
        filterRows();
      } catch (error) {
        if (current !== opening || !dialog.open) return;
        console.error(error);
        message.textContent = "读取应用列表失败，可以继续手动填写包名。";
      }
    });

    search.addEventListener("input", () => { if (current?.apps) filterRows(); });
    more.addEventListener("click", appendRows);
    cancel.addEventListener("click", () => dialog.close());
    apply.addEventListener("click", () => {
      const { editor, selected } = current;
      editor.value = [...selected].join("\n");
      editor.dispatchEvent(new Event("input", { bubbles: true }));
      dialog.close();
    });
    dialog.addEventListener("close", () => {
      current = null;
      group.replaceChildren();
      more.hidden = true;
      button.focus();
    });
  };
})();
