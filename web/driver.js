// 网卡故障排查（Windows）：步骤，以及填入驱动文件后自动生成命令的输入框。
// 与 README.md 的「Adapter stopped working after a Windows update」保持同步。
import {$, $$, esc, toast} from './arx.js';

export const SEE = "Get-CimInstance Win32_PnPSignedDriver | Where-Object DeviceID -match 'VID_0BDA&PID_B812|VID_2357&PID_(0115|0116|012D|0138)' | Format-List DeviceName, DriverProviderName, DriverVersion, InfName";
export const uses = inf => `Get-CimInstance Win32_PnPSignedDriver | Where-Object InfName -eq '${inf}' | Format-List DeviceName, DeviceID`;
export const remove = inf => `pnputil /delete-driver ${inf} /uninstall /force`;

// 输入内容 -> {inf: 'oem106.inf'} 或 {why: 问题说明}（'' = 尚未输入）。
// "106"、"oem106"、"OEM106.INF"、"InfName : oem106.inf" 均可识别。receivers：接收机所需的驱动文件。
// 只输出 oem<数字>.inf，确保以管理员身份运行的命令不被注入其他内容。
export function readInf(text, receivers = []) {
  const t = String(text || '').trim().toLowerCase().replace(/^.*(infname|published name)\s*:\s*/, '').replace(/^["']|["']$/g, '').trim();
  if (!t) return {why: ''};
  const m = t.match(/^(?:oem)?(\d{1,5})(?:\.inf)?$/);
  if (m) {
    const inf = `oem${Number(m[1])}.inf`;
    if (receivers.includes(inf)) return {why: `${inf} 是本机接收机的驱动，也就是正确的驱动，请勿删除。请填写 DriverProviderName 不是 libwdi 的那块网卡的 InfName。`};
    return {inf};
  }
  if (/rtl8812bu_winusb|802\.11ac_nic/.test(t)) return {why: '那是接收机驱动，是正确的驱动，请勿删除。'};
  if (/^oemn+(\.inf)?$/.test(t)) return {why: '请把 NN 换成你自己的编号，例如 oem106.inf。'};
  if (/^[\w.-]+\.inf$/.test(t)) return {why: `${t} 是 Windows 自带的驱动副本，无法移除。请留空并直接执行第 6 步。`};
  return {why: '这不是驱动文件名。格式应为 oem106.inf：字母 oem 加一串数字。'};
}

let S = {}, typed = null;  // typed：null = 未手动修改，使用应用自动找到的文件
// 应用找到的文件。拔下网卡期间仍保留（第 4 步要求拔下）：第 5 步还需要它。
let kept = [], keptGood = [];
export function driverFiles(st = S.state) {
  const now = [...new Set((st?.driver_problems || []).map(p => p.inf.toLowerCase()).filter(f => /^oem\d+\.inf$/.test(f)))];
  if (st?.receiver_infs?.length) keptGood = st.receiver_infs;
  if (now.length || st?.adapters?.length) kept = now;
  return kept.filter(f => !keptGood.includes(f));
}
const found = () => driverFiles();
const good = () => (driverFiles(), keptGood);
const value = () => typed ?? found()[0] ?? '';
const app = () => esc(S.state?.product || '本应用');

const copyRow = c => `<div class="drv-cmd"><code class="mono">${esc(c)}</code><button class="btn btn-sm" data-copy="${esc(c)}">复制</button></div>`;
const fillRow = k => `<div class="drv-cmd" data-fill="${k}"><code class="mono"></code><button class="btn btn-sm">复制</button></div>`;
const step = (n, title, body) => `<section class="drv-step"><h4><i>${n}</i>${title}</h4><div>${body}</div></section>`;
const list = (...a) => `<ol>${a.map(x => `<li>${x}</li>`).join('')}</ol>`;
// 看到的现象 -> 对应含义
const then = (...rows) => `<table class="table drv-then"><thead><tr><th>你看到的现象</th><th>该怎么做</th></tr></thead><tbody>${rows.map(([a, b, bad]) => `<tr${bad ? ' class="bad"' : ''}><td>${a}</td><td>${b}</td></tr>`).join('')}</tbody></table>`;

export function driverSteps() {
  const f = found();
  return `
    <p>Windows 更新有时会给接收网卡装上普通的 Wi-Fi 驱动。此时网卡会显示 <b>驱动错误</b> 或 <b>USB 2 · 速率过慢</b> 且无法出图。以下步骤会移除该驱动并装回收接机驱动，约需 5 分钟。</p>
    <div class="row drv-tools"><button class="btn btn-sm" data-copy-steps>复制全部步骤</button><span class="faint">执行第 5、6 步前必须关闭 ${app()}：请先把步骤粘贴到记事本中。</span></div>
    ${step(1, '以管理员身份打开终端', list(
      '右键点击<b>开始</b>按钮。',
      '点击<b>终端（管理员）</b>。Windows 10 中称为 <b>Windows PowerShell（管理员）</b>。',
      'Windows 询问时点击<b>是</b>。请保持此窗口打开：下面所有命令都输入到这里。'))}
    ${step(2, '检查网卡当前使用的驱动', list(
      '插上所有接收网卡。',
      `复制下面命令，粘贴到终端并按 <b>Enter</b>：${copyRow(SEE)}`,
      '查看每块网卡的 <b>DriverProviderName</b>：') + then(
      ['<span class="mono">libwdi</span>', '这块网卡的驱动正确。如果全部显示 libwdi，则问题不在驱动：请停在这里，换一个 USB 3 端口试试。'],
      ['其他值，通常是 <span class="mono">Realtek</span>', '这块网卡装错了驱动。记下它的 <b>InfName</b>，例如 <span class="mono">oem106.inf</span>，然后进入第 3 步。'],
      ['没有任何输出', 'Windows 没有识别到 RTL8812BU 网卡。请换一个 USB 端口后重新运行命令。']))}
    ${step(3, '填写驱动文件', `
      <p>${f.length ? `${app()} 在本机找到了 <b class="mono">${f.map(esc).join(', ')}</b>。请核对它是否就是第 2 步看到的 <b>InfName</b>；若不同，请改填你自己的编号。`
        : '填写第 2 步看到的 <b>InfName</b>。每台电脑的编号都不同，切勿照抄视频或别人的电脑。'}${f.length > 1 ? ' 有多个文件时，第 3 至第 5 步每个文件都要执行一次。' : ''}</p>
      <div class="drv-field"><label class="field"><span>驱动文件（InfName）</span><input class="input mono" data-inf placeholder="oem106.inf" maxlength="60" spellcheck="false" autocomplete="off" value="${esc(value())}"></label>
        ${f.length ? '<button class="btn" data-inf-reset>使用自动找到的文件</button>' : ''}<div class="drv-said" data-said aria-live="polite"></div></div>`)}
    ${step(4, '确认没有其他设备使用此驱动', `<p><b>笔记本上切勿跳过此步。</b>少数笔记本内置 Wi-Fi 使用同一驱动。</p>` + list(
      '<b>拔下所有接收网卡。</b>其他设备保持插着。',
      `复制下面命令到终端并按 <b>Enter</b>：${fillRow('uses')}`) + then(
      ['没有任何输出', '只有接收机使用此驱动。<b>把网卡插回去</b>，然后进入第 5 步。'],
      ['列出了任何设备', '<b>请停止，不要执行第 5 步。</b>该设备需要此驱动：它是本机自带的 Wi-Fi 或另一块 Wi-Fi 网卡。把接收网卡插回去，进入第 6 步。', true]))}
    ${step(5, '移除错误的驱动', list(
      `复制下面命令，但先不要执行：${fillRow('remove')}`,
      `关闭 ${app()}。`,
      '粘贴到终端并按 <b>Enter</b>。') + then(
      ['驱动程序包已删除', '进入第 6 步。'],
      ['拒绝访问', '终端没有以管理员身份打开。请重做第 1 步，再执行本步。'],
      ['找不到该文件', '编号有误或已变化。请重新执行第 2、3 步。']))}
    ${step(6, '装回收接机驱动', list(
      `确认 ${app()} 已关闭，且接收网卡都已插好。`,
      `打开<b>开始</b>菜单，输入 <b>Set up adapters</b>，打开 <b>${app()} - Set up adapters</b>。Windows 询问时点击<b>是</b>。`,
      '它会列出找到的网卡。按 <b>Y</b>。若提示某块网卡看起来像本机自带的 Wi-Fi，请按 <b>Enter</b> 保持原状。',
      '显示 <b>Done</b> 后，拔下网卡再插回。'))}
    ${step(7, '检查是否修好', list(
      `启动 ${app()} 并打开<b>网卡与扫描</b>。`,
      '查看<b>链路</b>一列：') + then(
      ['USB 3', '已修复。'],
      ['驱动错误', 'Windows 还装了另一份 Wi-Fi 驱动。请从第 2 步重新执行，这次的 InfName 会不同。'],
      ['USB 2 · 速率过慢', '驱动已正确，但端口速率太慢。请把网卡直接插到另一个 USB 3 端口。']))}
    <section class="drv-step"><h4>如果问题反复出现</h4><div><p>Windows 更新可能再次装上该驱动。在 <b>Windows 专业版</b>上可以阻止这件事，但这也会停止 Windows 更新安装其他所有驱动，请自行权衡。Windows 家庭版没有此设置：若问题重现请重复上述步骤。</p>${list(
      '打开<b>开始</b>菜单，输入 <b>gpedit.msc</b> 并按 <b>Enter</b>。',
      '打开<b>计算机配置 → 管理模板 → Windows 组件 → Windows 更新 → 管理 Windows 更新提供的更新</b>。',
      '打开<b>Windows 更新时不包含驱动程序</b>，选择<b>已启用</b>并点击<b>确定</b>。')}</div></section>
    <section class="drv-step"><h4>如果电脑自带 Wi-Fi 停止工作了</h4><div><p>并没有损坏，只是需要把它的驱动装回去。</p>${list(
      '先用其他方式联网：网线，或用 USB 数据线连接手机并开启<b>USB 网络共享</b>。',
      '拔下所有接收网卡。',
      '右键点击<b>开始</b>按钮，打开<b>设备管理器</b>。',
      '在<b>通用串行总线设备</b>下查找。如果 Wi-Fi 卡在其中，右键点击它，选择<b>卸载设备</b>，勾选同时删除驱动程序，然后点击<b>卸载</b>。',
      '点击<b>操作 → 扫描检测硬件改动</b>。Windows 通常会自动找回 Wi-Fi 驱动。',
      '仍然没有 Wi-Fi？打开<b>设置 → Windows 更新 → 高级选项 → 可选更新 → 驱动程序更新</b>，或到笔记本厂商支持页面下载 Wi-Fi 驱动。')}</div></section>`;
}

// 将文件填入第 4、5 步的命令；没有有效文件时这两条命令不可复制。
function fill(root) {
  const input = $('[data-inf]', root);
  if (!input) return;
  const r = readInf(input.value, good()), said = $('[data-said]', root);
  for (const row of $$('[data-fill]', root)) {
    const b = $('button', row), c = (row.dataset.fill === 'uses' ? uses : remove)(r.inf || 'oemNN.inf');
    $('code', row).textContent = c;
    row.classList.toggle('off', !r.inf);
    b.disabled = !r.inf;
    b.title = r.inf ? '' : '请先在第 3 步填写驱动文件';
    if (r.inf) b.dataset.copy = c; else delete b.dataset.copy;
  }
  said.className = 'drv-said ' + (r.inf ? 'good' : r.why ? 'bad' : '');
  said.textContent = r.inf ? `${r.inf} 已填入第 4、5 步的命令。` : r.why || '填写后会自动填入第 4、5 步的命令。';
  const back = $('[data-inf-reset]', root);
  if (back) back.disabled = r.inf === found()[0];
}

// 将步骤绘制到 box（仅在应用找到的文件变化时重绘）
export function showDriverSteps(box, state) {
  S = state;
  const sig = JSON.stringify([found(), good()]);
  if (box.dataset.sig === sig || box.contains(document.activeElement) && document.activeElement.matches('[data-inf]')) return;
  box.dataset.sig = sig;
  box.innerHTML = driverSteps();
  fill(box);
  if (box.dataset.wired) return;
  box.dataset.wired = 1;
  box.addEventListener('input', e => { if (e.target.matches('[data-inf]')) typed = e.target.value, fill(box); });
  box.addEventListener('click', e => {
    if (e.target.closest('[data-inf-reset]')) typed = null, $('[data-inf]', box).value = value(), fill(box);
    if (e.target.closest('[data-copy-steps]')) copyText(stepsText(box), '步骤已复制：请粘贴到记事本');
  });
}
export async function copyText(t, said = '已复制') {
  try { await navigator.clipboard.writeText(t); toast(said); } catch { prompt('请复制：', t); }
}

// 纯文本格式的步骤，命令中已填入驱动文件。
export function stepsText(box) {
  const out = [], line = n => n.textContent.replace(/\s+/g, ' ').trim();
  const walk = n => {
    for (const c of n.children) {
      if (c.matches('.drv-tools, .drv-field')) { if (c.matches('.drv-field')) out.push('驱动文件：' + (readInf($('input', c).value, good()).inf || '（在下方把 oemNN.inf 换成你自己的编号）')); }
      else if (c.matches('section')) {
        const h = $('h4', c), n = $('i', h);
        out.push('', n ? `第 ${n.textContent} 步：${line(h).slice(n.textContent.length).trim()}` : line(h));
        walk($('div', c));
      } else if (c.matches('ol')) [...c.children].forEach((li, i) => {
        const cmd = $('code', li), t = li.cloneNode(true);
        for (const x of $$('.drv-cmd', t)) x.remove();
        out.push(`  ${i + 1}. ${line(t)}`);
        if (cmd) out.push('', cmd.textContent, '');
      });
      else if (c.matches('table')) for (const r of $$('tbody tr', c)) out.push(`     - ${line(r.cells[0])}：${line(r.cells[1])}`);
      else out.push(line(c));
    }
  };
  walk(box);
  return out.join('\r\n').trim() + '\r\n';
}

// 「网卡与扫描」页的两个较简单问题的排查步骤
export const simpleSteps = (state) => {
  S = state;
  return {
    none: list('把网卡直接插到 <b>USB 3</b> 端口（通常是蓝色），不要经过扩展坞。',
      `关闭 ${app()}。`,
      `打开<b>开始</b>菜单，输入 <b>Set up adapters</b>，打开 <b>${app()} - Set up adapters</b>。Windows 询问时点击<b>是</b>。`,
      '它会列出找到的网卡。按 <b>Y</b>。若提示某块网卡看起来像本机自带的 Wi-Fi，请按 <b>Enter</b> 保持原状。',
      `显示 <b>Done</b> 后，拔下网卡再插回，启动 ${app()}。`,
      '如果工具<b>一块都没找到</b>，请换一个 USB 端口。仍找不到：这块网卡可能是其他芯片，只有 <b>RTL8812BU</b> 可用。'),
    slow: list('把网卡直接插到 <b>USB 3</b> 端口（通常是蓝色）：不要经过扩展坞或长延长线。',
      '点击本页顶部的<b>重新扫描 USB</b>，查看<b>链路</b>一列。',
      '仍显示 <b>USB 2</b>？逐个尝试其他 USB 3 端口，每换一次都重新扫描。',
      '每个端口都是 <b>USB 2</b>？可能是 Windows 改了驱动：打开下方的<b>驱动错误</b>。'),
  };
};
