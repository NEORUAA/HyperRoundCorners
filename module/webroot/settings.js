"use strict";

const configPath = "/data/adb/modules/hyperroundcorners/scope.conf";
const maxBytes = 16 * 1024;
const downloadName = "HyperRoundCorners-scope.conf";
const packageName = /^(?:android|[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)$/;
const ruleNames = ["system", "xiaomi", "miui"];
const modeNames = { exclude: "黑名单", include: "白名单" };

const configCommand = `
set -e
config='${configPath}'
test ! -L "$config"
test ! -e "$config" || test -f "$config"
`;

let callbackCount = 0;

function exec(command) {
  return new Promise((resolve, reject) => {
    const bridge = window.ksu;
    if (typeof bridge?.exec !== "function") {
      reject(new Error("KernelSU WebUI bridge is unavailable"));
      return;
    }
    const callbackName = `hrcExec_${Date.now()}_${callbackCount++}`;
    const timeout = setTimeout(() => {
      delete window[callbackName];
      reject(new Error("KernelSU command timed out"));
    }, 10000);
    const cleanup = () => {
      clearTimeout(timeout);
      delete window[callbackName];
    };
    // KernelSU invokes the named global callback with the command exit status and output.
    window[callbackName] = (code, stdout, stderr) => {
      cleanup();
      if (Number(code) === 0) {
        resolve(stdout ?? "");
      } else {
        reject(new Error(stderr || `KernelSU command exited with status ${code}`));
      }
    };
    try {
      bridge.exec(command, "{}", callbackName);
    } catch (error) {
      cleanup();
      reject(error);
    }
  });
}

function normalizePackages(input, mode) {
  const packages = new Set();
  const lines = input.split("\n");
  for (let index = 0; index < lines.length; index++) {
    const name = lines[index].trim();
    if (!name) continue;
    if (!packageName.test(name)) {
      throw new Error(`${modeNames[mode]}第 ${index + 1} 行的包名无效。`);
    }
    packages.add(name);
  }
  return Array.from(packages);
}

function parseConfig(content) {
  const config = { mode: "include", rules: [...ruleNames], exclude: [], include: [] };
  for (const row of content.split("\n")) {
    const line = row.trim();
    if (!line || line.startsWith("#")) continue;
    const separator = line.indexOf("=");
    const key = line.slice(0, separator);
    const value = line.slice(separator + 1);
    if (key === "mode" && (value === "exclude" || value === "include")) {
      config.mode = value;
    } else if (key === "rules") {
      const rules = value === "" ? [] : value.split(",");
      if (rules.some(rule => !ruleNames.includes(rule))) throw new Error("Invalid preset rule");
      config.rules = ruleNames.filter(rule => rules.includes(rule));
    } else if ((key === "exclude" || key === "include") && packageName.test(value)) {
      config[key].push(value);
    } else {
      throw new Error("Invalid scope configuration");
    }
  }
  for (const mode of ["exclude", "include"]) {
    config[mode] = [...new Set(config[mode])];
  }
  return config;
}

function serializeConfig(config) {
  return [
    `mode=${config.mode}`,
    `rules=${config.rules.join(",")}`,
    ...config.exclude.map(name => `exclude=${name}`),
    ...config.include.map(name => `include=${name}`),
    "",
  ].join("\n");
}

const byId = id => document.getElementById(id);
const form = byId("settings");
const modeControls = byId("mode-controls");
const ruleControls = byId("rule-controls");
const includeMode = byId("include-mode");
const excludeMode = byId("exclude-mode");
const editors = { exclude: byId("exclude"), include: byId("include") };
const rules = Object.fromEntries(ruleNames.map(rule => [rule, byId(`rule-${rule}`)]));
const status = byId("status");
const save = byId("save");
const importButton = byId("import-config");
const exportButton = byId("export-config");
const selectApps = byId("select-apps");
const transfer = byId("transfer");
const transferContent = byId("transfer-content");
const transferFile = byId("transfer-file");
const chooseFile = byId("choose-file");
const readConfig = byId("read-config");
const copyConfig = byId("copy-config");
const downloadConfig = byId("download-config");
let savedState = "";
let busy = true;

function currentState() {
  return {
    mode: includeMode.checked ? "include" : "exclude",
    rules: ruleNames.filter(rule => rules[rule].checked),
    exclude: editors.exclude.value,
    include: editors.include.value,
  };
}

function applyState(config) {
  includeMode.checked = config.mode === "include";
  excludeMode.checked = !includeMode.checked;
  for (const rule of ruleNames) {
    rules[rule].checked = config.rules.includes(rule);
  }
  for (const mode of ["exclude", "include"]) {
    editors[mode].value = config[mode].join("\n");
  }
}

function showStatus(message, isError = false) {
  status.textContent = message;
  status.dataset.error = String(isError);
}

function updateControls() {
  const state = currentState();
  byId("exclude-panel").hidden = state.mode === "include";
  byId("include-panel").hidden = state.mode === "exclude";
  modeControls.disabled = busy;
  ruleControls.hidden = state.mode === "exclude";
  ruleControls.disabled = busy;
  byId("mode-help").textContent = state.mode === "include"
    ? "只有符合规则或手动选中的应用启用模块。"
    : "名单内的应用保留系统圆角，其余应用全局生效。";
  const selected = new Set(state[state.mode].split("\n").map(name => name.trim()).filter(Boolean));
  byId("application-count").textContent = `${selected.size} 个应用`;
  selectApps.disabled = busy;
  editors.exclude.disabled = busy;
  editors.include.disabled = busy;
  save.disabled = busy || JSON.stringify(state) === savedState;
  importButton.disabled = busy;
  exportButton.disabled = busy;
}

form.addEventListener("input", () => {
  editors.exclude.removeAttribute("aria-invalid");
  editors.include.removeAttribute("aria-invalid");
  showStatus("");
  updateControls();
});

function readDraft() {
  const config = currentState();
  for (const mode of ["exclude", "include"]) {
    try {
      config[mode] = normalizePackages(config[mode], mode);
    } catch (error) {
      includeMode.checked = mode === "include";
      excludeMode.checked = !includeMode.checked;
      byId("manual-editor").open = true;
      updateControls();
      editors[mode].setAttribute("aria-invalid", "true");
      editors[mode].focus();
      showStatus(error.message, true);
      return;
    }
  }

  const content = serializeConfig(config);
  if (content.length > maxBytes) {
    showStatus("配置不得超过 16 KiB。", true);
    return;
  }
  return { config, content };
}

form.addEventListener("submit", async event => {
  event.preventDefault();
  if (save.disabled) return;

  const draft = readDraft();
  if (!draft) return;
  const { config, content } = draft;
  busy = true;
  updateControls();
  showStatus("正在保存…");
  try {
    // Only validated application IDs and fixed configuration tokens reach the shell.
    const prepareSystemRule = config.mode === "include" && config.rules.includes("system")
      ? 'sh "${config%/*}/service.sh" --once || test -s "${config%/*}/system-packages.list"'
      : "";
    await exec(`${configCommand}
${prepareSystemRule}
umask 077
temp=$(mktemp "$config.XXXXXX")
trap 'rm -f "$temp"' EXIT
printf '%s' '${content}' > "$temp"
mv -fT "$temp" "$config"
`);
    applyState(config);
    savedState = JSON.stringify(currentState());
    showStatus("已保存。普通应用在进程重启后生效，HyOS 应用需重启设备。");
  } catch (error) {
    console.error(error);
    showStatus("保存失败，请重试。", true);
  } finally {
    busy = false;
    updateControls();
  }
});

async function load() {
  showStatus("正在读取…");
  let content;
  try {
    content = await exec(`${configCommand}
if [ -f "$config" ]; then
  head -c ${maxBytes + 1} "$config"
fi
`);
  } catch (error) {
    console.error(error);
    showStatus("读取失败，请通过支持 WebUI 的模块管理器重新打开。", true);
    return;
  }

  try {
    if (new TextEncoder().encode(content).length > maxBytes) throw new Error("Scope configuration exceeds 16 KiB");
    applyState(parseConfig(content));
  } catch (error) {
    console.error(error);
    importButton.disabled = false;
    showStatus("现有配置无效，导入有效配置后即可修复。", true);
    return;
  }

  savedState = JSON.stringify(currentState());
  busy = false;
  showStatus("");
  updateControls();
}

function showTransferStatus(message, isError = false) {
  const output = byId("transfer-status");
  output.textContent = message;
  output.dataset.error = String(isError);
}

function openTransfer(kind, content = "") {
  const importing = kind === "import";
  const supportsDownload = typeof window.ksu_download?.save === "function" && window.ksu_download_enabled;
  byId("transfer-title").textContent = importing ? "导入配置" : "导出配置";
  transferContent.value = content;
  transferContent.readOnly = !importing;
  transferContent.placeholder = importing ? "粘贴配置文本" : "";
  transferFile.value = "";
  chooseFile.hidden = !importing;
  readConfig.hidden = !importing;
  copyConfig.hidden = importing;
  downloadConfig.hidden = importing || !supportsDownload;
  showTransferStatus(importing ? "载入后可预览，点击保存才会应用。" : "");
  transfer.showModal();
}

importButton.addEventListener("click", () => openTransfer("import"));
exportButton.addEventListener("click", () => {
  const draft = readDraft();
  if (draft) openTransfer("export", draft.content);
});
byId("close-transfer").addEventListener("click", () => transfer.close());
chooseFile.addEventListener("click", () => transferFile.click());

transferFile.addEventListener("change", async () => {
  const file = transferFile.files[0];
  if (!file) return;
  if (file.size > maxBytes) {
    showTransferStatus("配置不得超过 16 KiB。", true);
    return;
  }
  try {
    const content = await file.text();
    if (transfer.open && transferFile.files[0] === file) {
      transferContent.value = content;
      showTransferStatus("已读取文件，点击载入编辑区预览。");
    }
  } catch (error) {
    console.error(error);
    if (transfer.open && transferFile.files[0] === file) {
      showTransferStatus("读取文件失败，可粘贴配置文本。", true);
    }
  }
});

readConfig.addEventListener("click", () => {
  const content = transferContent.value;
  if (!content.split("\n").some(line => line.trim() && !line.trimStart().startsWith("#"))) {
    showTransferStatus("配置为空。", true);
    return;
  }
  if (new TextEncoder().encode(content).length > maxBytes) {
    showTransferStatus("配置不得超过 16 KiB。", true);
    return;
  }

  let config;
  try {
    config = parseConfig(content);
  } catch {
    showTransferStatus("配置格式无效。", true);
    return;
  }
  if (serializeConfig(config).length > maxBytes) {
    showTransferStatus("配置不得超过 16 KiB。", true);
    return;
  }
  applyState(config);
  busy = false;
  editors.exclude.removeAttribute("aria-invalid");
  editors.include.removeAttribute("aria-invalid");
  transfer.close();
  updateControls();
  showStatus(save.disabled ? "导入内容与当前设置一致。" : "已载入编辑区，点击保存以应用设置。");
});

copyConfig.addEventListener("click", async () => {
  try {
    await navigator.clipboard.writeText(transferContent.value);
    showTransferStatus("已复制配置。");
  } catch {
    transferContent.focus();
    transferContent.select();
    showTransferStatus("已选中文本，可长按复制。");
  }
});

downloadConfig.addEventListener("click", () => {
  const blob = new Blob([transferContent.value], { type: "text/plain;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = downloadName;
  link.click();
  // Give the manager's download handler time to read the Blob.
  setTimeout(() => URL.revokeObjectURL(url), 10000);
  showTransferStatus("已提交下载，请查看下载内容。");
});

function enableEdgeToEdge() {
  const bridge = window.ksu;
  try {
    if (typeof bridge?.enableEdgeToEdge === "function") {
      bridge.enableEdgeToEdge(true);
    } else if (typeof bridge?.enableInsets === "function") {
      bridge.enableInsets(true);
    }
  } catch (error) {
    console.warn("Failed to enable edge-to-edge mode:", error);
  }
}

enableEdgeToEdge();
window.createAppPicker(
  selectApps,
  () => includeMode.checked ? editors.include : editors.exclude,
  () => ({
    mode: includeMode.checked ? "include" : "exclude",
    rules: ruleNames.filter(rule => rules[rule].checked),
  }),
);
load();
