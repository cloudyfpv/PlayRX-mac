// The Analyser page: what else is on the air around an adapter, what it does to the video, and what to change.
// The radio side (src/radio/analyse.cpp) sweeps and names what it hears; read() here turns that into advice.
import {$, $$, esc, get, post, toast, ask, fit, cssVar, every} from './arx.js';

const BANDS = {
  fpv: {name: '5.8 GHz 图传频段', lo: 5635, hi: 5965, grid: 'g5', tick: 20},
  '5g': {name: '整个 5 GHz', lo: 5150, hi: 5990, grid: 'g5', tick: 50},
  '2g': {name: '2.4 GHz', lo: 2400, hi: 2484, grid: 'g24', tick: 10},
};
const inFpv = s => s.hi > 5640 && s.lo < 5960;
const quantile = (a, q) => { const b = a.filter(v => v != null).sort((x, y) => x - y); return b.length ? b[Math.min(b.length - 1, Math.floor(q * b.length))] : null; };
const list = a => (a.length < 2 ? a.join('') : a.slice(0, -1).join('、') + ' 和 ' + a[a.length - 1]);
const VIDEO = ['analog', 'hdzero'];

// Pure: what was heard -> what it is, how each channel fares and what to do.
// j: /api/analyser; feeds: [{name, channel, mhz}] in use; channels: [{name, mhz}]; o: {slot: 'feed' | 'pilot', low: the
// quietest noise this adapter has had, gate: antenna 2 may be a gate antenna}
export function read(j, feeds, channels, o = {}) {
  const word = o.slot || 'feed';
  const g5 = j.g5, vid = g5 ? quantile(g5.med.slice(Math.round((5640 - g5.lo) / g5.cell), Math.round((5960 - g5.lo) / g5.cell)), .15) : null,
    noise5 = vid ?? (g5 ? quantile(g5.med, .15) : null),  // of the video band: an adapter's own noise differs by 10 dB from one end of 5 GHz to the other
    noise24 = j.g24 ? quantile(j.g24.med, .15) : null;
  const near = mhz => channels.filter(c => 'RFABEL'.includes(c.name[0]) && Math.abs(c.mhz - mhz) <= 6)
    .sort((a, b) => Math.abs(a.mhz - mhz) - (a.name[0] === 'R') - Math.abs(b.mhz - mhz) + (b.name[0] === 'R'))[0];  // (Raceband when it is as good as level)
  const src = (j.sources || []).filter(s => s.kind !== 'steady' || s.db >= 8).map(  // (less is the adapter's own ripple)
    s => {
    const own = s.mhz > 5000 && [...VIDEO, 'steady', 'tone'].includes(s.kind) ? feeds.find(f => Math.abs(f.mhz - s.mhz) < 7) : null;
    return {...s, own};
  });

  // ---- the list: neighbouring Wi-Fi channels of about the same strength are one network using a wide channel
  const found = [];
  const wifi = src.filter(s => s.kind === 'wifi').sort((a, b) => a.mhz - b.mhz);
  for (const s of wifi) {
    const p = found[found.length - 1];
    if (p && s.mhz > 3000 && s.ch - p.chs[p.chs.length - 1] === 4 && Math.abs(p.db - s.db) < 9) {
      p.chs.push(s.ch), p.hi = s.hi, p.mhz = (p.lo + p.hi) / 2, p.duty = Math.max(p.duty, s.duty), p.db = Math.max(p.db, s.db);
    } else found.push({...s, chs: [s.ch]});
  }
  for (const s of found) {
    const near = s.mhz < 3000 && s.detail !== 'ofdm' ? '附近 ' : '';  // (2.4 GHz channels overlap: only a confirmed one is sure)
    s.name = `Wi-Fi ${near}信道 ${s.chs.length > 1 ? `${s.chs[0]}–${s.chs[s.chs.length - 1]}` : s.chs[0]}`;
    s.short = `Wi-Fi ${s.chs.length > 1 ? `${s.chs[0]}–${s.chs[s.chs.length - 1]}` : s.chs[0]}`;
    s.what = s.duty < .01 ? '存在但当前几乎无人使用的网络，有人使用时干扰会变严重。'
      : s.duty < .15 ? '使用量较小的网络。' : '繁忙的网络。';
  }
  for (const s of src) {
    if (s.kind === 'wifi') continue;
    const ch = near(s.mhz);
    const at = ch ? `（${ch.name}）` : '';
    const t = {
      analog: ['模拟图传' + at, '模拟' + (ch?.name || ''), s.own ? `这是你的 ${s.own.name}，位于 ${s.own.channel}。` : '模拟图传发射机：别人的穿越机，或你自己忘关的机器。'],
      hdzero: ['HDZero' + at, 'HDZero ' + (ch?.name || ''), s.own ? `这是你的 ${s.own.name}，位于 ${s.own.channel}。` : 'HDZero 图传发射机：别人的穿越机，或你自己忘关的机器。'],
      hopping: ['蓝牙或遥控链路', '蓝牙 / 遥控', '在 2.4 GHz 全频段跳动的短脉冲：耳机、鼠标、手机，或 ExpressLRS 等 2.4 GHz 遥控，在此处难以区分。'],
      beacons: ['蓝牙（空闲）', '蓝牙', '蓝牙设备广播信号，无害。'],
      microwave: ['微波炉', '微波炉', '随加热启停，覆盖整个 2.4 GHz。炉子停了它就消失。'],
      steady: ['未知持续信号' + at, '未知', s.own ? `可能是你的 ${s.own.name}（${s.own.channel}），但无法解析出画面。` : '持续存在且带宽较宽，未发现模拟或 HDZero 画面：其他数字图传（DJI、Walksnail）、无线摄像头或视频发射器。'],
      bursts: ['未知突发信号', '未知突发', '时有时无且不是 Wi-Fi：其他数字图传（DJI、Walksnail）或无线链路。'],
      noise: ['宽频段噪声', '噪声', '没有单一发射源，通常是网卡附近的电子设备干扰。'],
      tone: ['窄带持续信号' + at, '窄带信号', s.own ? `可能是你的 ${s.own.name}，但没有摄像头画面。` : '未接摄像头的图传发射机就是如此；电脑或网卡自身的杂散噪声也可能这样。'],
    }[s.kind];
    if (t) found.push({...s, name: t[0], short: t[1].trim(), what: t[2]});
  }
  // stretches where the noise itself is higher than in the rest of the band
  if (vid != null) {
    const W = Math.round(20 / g5.cell);
    // against the quietest stretch within 100 MHz: the adapter's own noise slopes by some 7 dB over the band
    const around = i => Math.min(...[-5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5].map(k => i + k * W).filter(a => a >= 0 && a + W <= g5.med.length).map(a => quantile(g5.med.slice(a, a + W), .3) ?? 999));
    for (let i = Math.round((5640 - g5.lo) / g5.cell); i + W <= g5.med.length; i += W) {
      if (g5.lo + i * g5.cell >= 5960) break;
      const lo = g5.lo + i * g5.cell, hi = lo + 20, part = g5.med.slice(i, i + W);
      if (part.filter(v => v != null).length < W * .8) continue;
      const up = quantile(part, .3) - around(i);
      if (up < 7 || found.some(s => s.duty > .4 && s.kind !== 'rise' && s.lo < hi && s.hi > lo)
        || found.some(s => s.kind !== 'rise' && s.db > up + 6 && s.lo - 22 < hi && s.hi + 22 > lo)) continue;  // (a strong signal's own skirts)
      const p = found.find(s => s.kind === 'rise' && s.hi === lo);
      if (p) p.hi = hi, p.db = Math.max(p.db, up), p.mhz = (p.lo + p.hi) / 2;
      else found.push({kind: 'rise', mhz: lo + 10, lo, hi, db: up, duty: 1, name: '噪声抬高', short: '噪声抬高', what: '此段底噪高于频段其他位置，通常是网卡附近的电子设备造成。'});
    }
  }

  // ---- each video channel
  const rate = c => {
    const mine = feeds.find(f => Math.abs(f.mhz - c.mhz) < 3);
    const hits = found.filter(s => s.mhz > 3000 && !(s.own && (!mine || s.own === mine)) && (s.kind === 'tone' ? Math.abs(s.mhz - c.mhz) < 9 : VIDEO.includes(s.kind) ? Math.abs(s.mhz - c.mhz) < 18 : s.lo + 2 < c.mhz + 8 && s.hi - 2 > c.mhz - 8));
    const video = hits.filter(s => VIDEO.includes(s.kind));
    const bad = hits.filter(s => !VIDEO.includes(s.kind) && s.kind !== 'tone' && (s.duty >= .02 && s.db >= 12));
    const near2 = found.filter(s => s.own && Math.abs(s.mhz - c.mhz) < 18 && s.own !== mine);
    const seen = g5 && g5.med[Math.floor((c.mhz - g5.lo) / g5.cell)] != null;
    return {...c, mine, hits, state: !seen ? 'unknown' : video.length ? 'taken' : bad.length ? 'busy' : hits.length ? 'some' : near2.length && !mine ? 'near' : 'clear'};
  };
  const chans = channels.filter(c => 'RF'.includes(c.name[0])).map(rate);
  const free = chans.filter(c => c.state === 'clear' && !c.mine);
  // the ones to suggest: Raceband first, the furthest from everything heard
  const room = c => Math.min(999, ...found.filter(s => s.mhz > 3000).map(s => Math.max(s.lo - c.mhz, c.mhz - s.hi)), ...feeds.map(f => Math.abs(f.mhz - c.mhz)));
  const best = [...free].sort((a, b) => (b.name[0] === 'R') - (a.name[0] === 'R') || room(b) - room(a)).slice(0, 3);
  const bestTxt = best.length ? list(best.map(c => c.name)) : '';

  // ---- what to do, the most useful first
  const todo = [];
  const add = (sev, title, text) => todo.push({sev, title, text});
  if (j.overload_mhz) add('bad', '网卡旁边有极强的信号', `在 ${Math.round(j.overload_mhz)} MHz 处信号强到超出网卡承受范围，会淹没较弱信号。请把网卡移离任何已通电的穿越机及路由器至少 2 米。`);
  const clash = feeds.map(f => ({f, r: rate({name: f.channel, mhz: f.mhz})})).filter(x => ['busy', 'some', 'taken'].includes(x.r.state));
  for (const {f, r} of clash) {
    const h = r.hits.slice().sort((a, b) => b.duty * 40 + b.db - a.duty * 40 - a.db)[0];
    add(r.state === 'some' ? 'warn' : 'bad', `${f.name} 的 ${f.channel} 与${h.kind === 'wifi' ? h.short : h.name}频率冲突`,
      (bestTxt ? `建议改到 ${bestTxt.replace(' 和 ', ' 或 ')}，此处较干净` : '此处没有其他干净信道') +
      (h.kind === 'wifi' ? '，或把该 Wi-Fi 改到 36、40、44 或 48 信道。' : h.kind === 'rise' || h.kind === 'noise' ? '，或把网卡远离电脑。' : '。'));
  }
  const w58 = found.filter(s => s.kind === 'wifi' && s.mhz > 3000 && inFpv(s));
  if (w58.length) {
    const strong = Math.max(...w58.map(s => s.db)) > 35;
    add(w58.some(s => s.duty >= .02 && s.db >= 12) ? 'warn' : 'info', `Wi-Fi 占用了图传频段（${list(w58.map(s => s.short.replace('Wi-Fi ', '信道 ').replace(/^信道 (.*–.*)$/, '信道 $1')))}）`,
      `如果是你的路由器，请把 5 GHz 信道设为 36、40、44 或 48，远离图传信道。${strong ? '信号很强说明距离很近，可能是本机自带的 Wi-Fi：关掉本机 Wi-Fi 看它是否消失，或改用网线。' : '如果是邻居的 Wi-Fi，请选择避开它的图传信道，并让网卡与穿越机之间无墙体或身体遮挡。'}`);
  }
  const rise = found.filter(s => (s.kind === 'rise' || s.kind === 'noise') && s.mhz > 3000 && inFpv(s));
  if (rise.length) add('warn', `${list(rise.map(s => `${Math.round(s.lo)}–${Math.round(s.hi)} MHz`))} 噪声高于正常水平`, '网卡附近有电气设备干扰。请用 USB 3 延长线把网卡移到距离电脑、显示器、U 盘和电源 1 米以上，再重新检测。');
  const up = noise5 != null && o.low != null ? noise5 - o.low : 0;
  if (up > 5) add('warn', `底噪比该网卡最安静时高 ${Math.round(up)} dB`, '说明换位置或换时间曾更安静。请抬高网卡、远离电脑后再检测。');
  const others = found.filter(s => VIDEO.includes(s.kind) && !s.own && s.mhz > 3000);
  if (others.length) add('warn', `有其他图传发射机在工作（${list(others.map(s => near(s.mhz)?.name || Math.round(s.mhz) + ' MHz'))}）`, '尽量与其相隔两个 Raceband 信道。若是自己的机器，请关闭或设为 pit 模式直至起飞。');
  const odd = found.filter(s => ['steady', 'bursts', 'tone'].includes(s.kind) && !s.own && s.mhz > 3000 && inFpv(s));
  if (odd.length) add('info', `${list(odd.map(s => Math.round(s.mhz) + ' MHz'))} 有未知信号`, '保持本页运行，逐一关闭摄像头、婴儿监视器、其他穿越机、USB 设备；图表上消失的那一刻，刚关掉的设备就是干扰源。');
  // the two antennas: compare what both hear well
  const both = found.filter(s => s.db_b > -90 && s.mhz > 3000 && Math.max(s.db, s.db_b) > 18);
  const diff = both.length ? quantile(both.map(s => s.db - s.db_b), .5) : 0;
  if (Math.abs(diff) > 12) add('info', `天线 ${diff > 0 ? 2 : 1} 接收明显弱于天线 ${diff > 0 ? 1 : 2}（相差 ${Math.round(Math.abs(diff))} dB）`, `请检查是否拧紧、是否为 5.8 GHz 天线。${o.gate ? '若是背向的门天线，属正常现象。' : ''}`);
  const mw = found.find(s => s.kind === 'microwave');
  const bt = found.find(s => s.kind === 'hopping');
  if (mw) add('info', '微波炉正在工作', '不会影响 5.8 GHz 图传，但可能干扰 2.4 GHz 遥控链路。请让发射机远离微波炉，或等它加热结束。');
  if (bt || found.some(s => s.kind === 'wifi' && s.mhz < 3000)) {
    add('info', '2.4 GHz 正在被占用（' + (bt ? '蓝牙或遥控' : 'Wi-Fi') + '）', '不会影响 5.8 GHz 图传，只影响 2.4 GHz 遥控：若你的遥控丢包，请把路由器或蓝牙设备移离飞行位置。');
  }
  todo.sort((a, b) => ['bad', 'warn', 'info'].indexOf(a.sev) - ['bad', 'warn', 'info'].indexOf(b.sev));
  const verdict = todo.some(t => t.sev === 'bad') ? 'bad' : todo.some(t => t.sev === 'warn') ? 'warn' : 'good';
  const head = {bad: '起飞前请先调整', warn: '可用，但还能更好', good: '这里位置不错'}[verdict];
  const seen = chans.filter(c => c.state !== 'unknown').length;
  const sum = !seen ? '' : bestTxt ? `最适合另一路${word === 'feed' ? '画面' : '飞手'}的信道：${bestTxt}。` : '没有完全干净的图传信道。';
  found.sort((a, b) => (b.mhz > 3000 && inFpv(b)) - (a.mhz > 3000 && inFpv(a)) || (b.mhz > 3000) - (a.mhz > 3000) || a.mhz - b.mhz);
  return {found, chans, best, todo, verdict, head, sum, noise5, noise24};
}

const store = (k, v) => { try { if (v === undefined) return JSON.parse(localStorage.getItem('arx.an.' + k) || 'null'); localStorage.setItem('arx.an.' + k, JSON.stringify(v)); } catch { return null; } };
const CH = {clear: ['干净', 'pill-good'], some: ['轻微', 'pill-warn'], busy: ['拥挤', 'pill-bad'], taken: ['已占用', 'pill-bad'], near: ['紧邻你的频点', 'pill-warn'], unknown: ['–', 'plain']};
const often = s => (s.duty >= .9 ? '持续' : s.duty < .01 ? '少于 1% 时间' : `${Math.round(s.duty * 100)}% 时间`);
const colour = v => {
  const st = [[17, 17, 19], [20, 60, 120], [0, 160, 190], [245, 179, 1], [255, 255, 255]];
  const x = Math.max(0, Math.min(.999, v)) * (st.length - 1), i = Math.floor(x), f = x - i;
  return st[i].map((q, k) => Math.round(q + (st[i + 1][k] - q) * f));
};

// app: {S, onState, usedSlots, isRx, adapterName}
export function view(el, app) {
  const {S, onState, usedSlots, isRx, adapterName} = app;
  const word = isRx() ? '画面' : '飞手';
  let alive = true, j = {}, r = null, band = 'fpv', hold = [], wfAt = -1, adSig = '', pick = store('adapter') || '', busy = false, note = '';
  el.innerHTML = `
    <div class="view-head"><h1>信号分析器</h1><span class="sub an-subt">查看此处的空中干扰</span><div class="spacer"></div>
      <select class="select an-ad" id="an-ad" title="选择用于监听的网卡"></select>
      <button class="btn" id="an-stop">停止</button><button class="btn btn-primary" id="an-go">检测此位置</button></div>
    <div class="card an-sum" id="an-sum"></div>
    <div class="card"><div class="card-h"><div class="seg" id="an-band">${Object.entries(BANDS).map(([k, b]) => `<button data-b="${k}">${b.name}</button>`).join('')}</div>
      <div class="spacer"></div><span class="faint an-read" id="an-read"></span>
      <div class="legend"><span><i style="background:var(--series-b)"></i>平均</span><span><i style="background:var(--series-a)"></i>峰值</span></div></div>
      <div class="card-b stack"><canvas class="graph" id="an-sp" style="height:260px"></canvas><canvas class="graph" id="an-wf" style="height:110px;image-rendering:pixelated"></canvas>
        <div class="hint">高度表示信号高出底噪多少。下方为随时间变化的频谱图（最新在最上方）。</div></div></div>
    <div class="grid-2 an-grid"><div>
      <div class="card"><div class="card-h"><h3>调整建议</h3></div><div class="card-b" id="an-todo"></div></div>
      <div class="card"><div class="card-h"><h3>监听到的信号</h3></div><div class="card-b flush"><table class="table an-src"><thead><tr><th>来源</th><th class="r">MHz</th><th class="r">强度</th><th class="r">占空</th></tr></thead><tbody id="an-src"></tbody></table></div></div>
      </div><div class="card"><div class="card-h"><h3>图传信道</h3></div><div class="card-b flush" id="an-ch"></div></div></div>
    <div class="card"><div class="card-h"><h3>位置对比</h3><span class="faint">找出最适合放网卡的位置</span><div class="spacer"></div><button class="btn btn-sm" id="an-clear">清空列表</button><button class="btn btn-sm" id="an-save">保存此位置</button></div>
      <div class="card-b flush"><table class="table"><thead><tr><th>位置</th><th>网卡</th><th class="r">干净信道</th><th class="r">底噪</th><th class="r">你的穿越机</th><th></th></tr></thead><tbody id="an-spots"></tbody></table></div></div>`;
  const feeds = () => usedSlots().filter(s => !s.video).map(s => ({name: s.name, channel: s.channel, mhz: s.mhz}));
  const lows = () => store('low') || {};

  function render() {
    const on = !!j.running, ads = S.state?.adapters || [];
    // the adapter list: spares first, a feed's own says so
    const slotOf = id => usedSlots().find(s => s.adapter === id);
    const sig = JSON.stringify([ads.map(a => [a.id, a.label, a.user]), on, j.adapter]);
    const sel = $('#an-ad', el);
    if (sig !== adSig && document.activeElement !== sel) {
      adSig = sig;
      const order = [...ads].sort((a, b) => !!slotOf(a.id) - !!slotOf(b.id));
      if (!ads.some(a => a.id === pick)) pick = order[0]?.id || '';
      sel.innerHTML = order.map(a => `<option value="${esc(a.id)}">${esc(adapterName(a.id))} · ${slotOf(a.id) ? esc(slotOf(a.id).name) : '空闲'}</option>`).join('') || '<option value="">未找到网卡</option>';
      sel.value = on ? j.adapter : pick;
    }
    sel.disabled = on || !ads.length;
    $('#an-go', el).disabled = busy || !ads.length || j.checking;
    $('#an-go', el).textContent = j.checking ? `检测中 ${Math.round(100 * j.done / Math.max(1, j.total))}%` : j.checked ? '重新检测' : '检测此位置';
    $('#an-stop', el).disabled = !on;
    $$('#an-band button', el).forEach(b => b.classList.toggle('on', b.dataset.b === band));
    const has = r && r.noise5 != null || r && r.noise24 != null;
    const done = has && !j.checking;
    const s = $('#an-sum', el);
    const paused = on && j.slot ? usedSlots().find(x => x.slot === j.slot) : null;
    const pause = paused ? ` <span class="faint">${esc(paused.name)} 已暂停，直到你点停止或离开本页。</span>` : '';
    s.innerHTML = j.checking ? `<div class="an-bar"><i style="width:${100 * j.done / Math.max(1, j.total)}%"></i></div><b>正在监听 5 GHz 与 2.4 GHz…</b><p>请保持网卡不动，关闭穿越机以便只看干扰。${pause}</p>`
      : done ? `<b class="an-${r.verdict}">${esc(r.head)}</b><p>${esc(j.checked ? r.sum : '只检测了部分频段，请点「检测此位置」获取完整结果。')}${pause}</p>`
      : `<b>找出干扰画面的原因</b><p>把网卡放到打算使用的位置，关闭穿越机，点「检测此位置」。它会监听约 1 分钟，识别 Wi-Fi、蓝牙、其他图传与噪声，并给出调整建议。监听期间该网卡的${word}会暂停。</p>`;
    if (j.note || note) s.innerHTML += `<p class="an-warn">${esc(note || '已停止：' + j.note + '。')}</p>`;
    $('#an-todo', el).innerHTML = !has || j.checking ? `<div class="empty">${j.checking ? '仍在监听…' : '尚未检测。'}</div>`
      : r.todo.length ? r.todo.map(t => `<div class="an-do ${t.sev}"><i></i><div><b>${esc(t.title)}</b><p>${esc(t.text)}</p></div></div>`).join('')
      : `<div class="an-do good"><i></i><div><b>无需调整</b><p>图传频段未发现干扰。</p></div></div>`;
    $('#an-src', el).innerHTML = r?.found.length ? r.found.map(f => `<tr><td><b>${esc(f.name)}</b><div class="faint">${esc(f.what)}</div></td><td class="r">${f.kind === 'wifi' || f.hi - f.lo > 21 ? `${Math.round(f.lo)}–${Math.round(f.hi)}` : Math.round(f.mhz)}</td><td class="r">${Math.round(f.db)} dB</td><td class="r">${often(f)}</td></tr>`).join('')
      : `<tr><td colspan="4"><div class="empty">${j.checking ? '仍在监听…' : has ? '只有背景底噪。' : '尚未检测。'}</div></td></tr>`;
    const row = c => `<div class="an-c${c.mine ? ' mine' : ''}" title="${esc(c.hits.map(h => h.name).join(', ') || (c.mine ? c.mine.name : ''))}"><b>${esc(c.name)}</b><span class="faint">${c.mhz}</span><span class="pill plain ${CH[c.state][1]}">${CH[c.state][0]}</span></div>`;
    const cs = r?.chans || [];
    $('#an-ch', el).innerHTML = cs.length ? `<div class="an-chs"><div>${cs.filter(c => c.name[0] === 'R').map(row).join('')}</div><div>${cs.filter(c => c.name[0] === 'F').map(row).join('')}</div></div>` : '<div class="empty">尚未检测。</div>';
    spots();
    $('#an-save', el).disabled = !j.checked || j.checking;
    $('#an-save', el).title = j.checked ? '' : '请先检测此位置';
  }

  function spots() {
    const l = store('spots') || [];
    const low = Math.min(...l.map(s => s.noise));
    // with the quad heard at every spot: where it stands highest over the noise; else the most clear channels, then the quietest
    const quad = l.length > 1 && l.every(s => s.quad != null);
    const top = l.length > 1 ? [...l].sort((a, b) => (quad ? b.quad - a.quad : 0) || b.clear - a.clear || a.noise - b.noise)[0] : null;
    const h = l.map((s, i) => `<tr><td><input class="input inline" data-i="${i}" value="${esc(s.name)}" maxlength="40">${s === top ? '<span class="pill pill-good plain">目前最佳</span>' : ''}</td><td>${esc(s.adapter)}</td><td class="r">${s.clear} / ${s.of}</td>
      <td class="r">${s.noise - low < .5 ? '最安静' : `+${Math.round(s.noise - low)} dB`}</td><td class="r">${s.quad == null ? '–' : Math.round(s.quad) + ' dB'}</td><td class="r"><button class="btn btn-sm btn-ghost" data-del="${i}">移除</button></td></tr>`).join('')
      || '<tr><td colspan="6"><div class="empty">检测一个位置并保存，移动网卡后再检测。若要比较各位置接收穿越机信号的强弱，请每次把穿越机放在同一位置并保持开机。</div></td></tr>';
    const b = $('#an-spots', el);
    if (b.dataset.h !== h && !b.contains(document.activeElement)) b.dataset.h = h, b.innerHTML = h;
    $('#an-clear', el).disabled = !l.length;
  }

  function draw(fresh) {
    const B = BANDS[band], c = $('#an-sp', el), d = fit(c), g = c.getContext('2d'), w = c.width, h = c.height, G = j[B.grid];
    g.clearRect(0, 0, w, h);
    const top = 30 * d, bot = h - 34 * d, X = m => (m - B.lo) / (B.hi - B.lo) * w, Y = v => bot - Math.max(0, Math.min(60, v)) / 60 * (bot - top);
    g.font = `${11 * d}px ${cssVar('--font')}`;
    const text = (t, x, y, col) => { const tw = g.measureText(t).width; g.fillStyle = col; g.fillText(t, Math.max(3 * d, Math.min(w - tw - 3 * d, x - tw / 2)), y); return tw; };
    g.strokeStyle = '#26262a';
    for (let v = 0; v <= 60; v += 20) { g.beginPath(); g.moveTo(0, Y(v)); g.lineTo(w, Y(v)); g.stroke(); if (v) { g.fillStyle = cssVar('--text-3'); g.fillText(`${v} dB`, 4 * d, Y(v) - 3 * d); } }
    // MHz along the bottom: fewer when it is narrow
    const every = [1, 2, 4].find(k => (B.hi - B.lo) / (B.tick * k) * 48 * d < w) || 4;
    for (let m = Math.ceil(B.lo / B.tick) * B.tick; m <= B.hi; m += B.tick * every) text(String(m), X(m), h - 5 * d, cssVar('--text-3'));
    const mine = feeds();
    const marks = band === '2g' ? [1, 6, 11, 13].map(n => ({name: 'Wi-Fi ' + n, mhz: 2407 + 5 * n})) : S.channels.filter(k => k.name[0] === 'R');
    if (band !== '5g' || w > 700 * d) for (const m of marks) text(m.name, X(m.mhz), h - 20 * d, mine.some(f => Math.abs(f.mhz - m.mhz) < 3) ? cssVar('--accent') : cssVar('--text-2'));
    const ref = r && (band === '2g' ? r.noise24 : r.noise5);
    if (!G || ref == null) { text(j.checking ? '仍在监听…' : '请点「检测此位置」', w / 2, h / 2, cssVar('--text-3')); return; }
    // what is what: a band behind the curve, its name on top (two rows, so neighbours do not run together)
    const ends = [-1e9, -1e9];
    for (const s of [...r.found].sort((a, b) => a.mhz - b.mhz)) {
      if (s.hi < B.lo || s.lo > B.hi) continue;
      const col = s.own ? '74,222,128' : s.kind === 'wifi' ? '57,135,229' : VIDEO.includes(s.kind) ? '248,113,113' : '161,161,170';
      const a = X(Math.max(B.lo, s.lo)), z = X(Math.min(B.hi, s.hi));
      g.fillStyle = `rgba(${col},.14)`; g.fillRect(a, top, Math.max(2 * d, z - a), bot - top);
      const mid = (a + z) / 2, tw = g.measureText(s.short).width, k = mid - tw / 2 > ends[0] ? 0 : mid - tw / 2 > ends[1] ? 1 : -1;
      if (k >= 0) { text(s.short, mid, (12 + 13 * k) * d, `rgb(${col})`); ends[k] = Math.max(mid, tw / 2) + tw / 2 + 8 * d; }
    }
    const i0 = Math.max(0, Math.floor((B.lo - G.lo) / G.cell)), i1 = Math.min(G.mean.length, Math.ceil((B.hi - G.lo) / G.cell));
    const line = (arr, col, fill) => {
      let up = false;
      g.beginPath();
      for (let i = i0; i < i1; i++) {
        if (arr[i] == null) { up = false; continue; }
        const x = X(G.lo + (i + .5) * G.cell), y = Y(arr[i] - ref);
        if (up) g.lineTo(x, y); else g.moveTo(x, y);
        up = true;
      }
      g.strokeStyle = col; g.lineWidth = d * (fill ? 1.5 : 1); g.stroke(); g.lineWidth = d;
    };
    if (hold.length !== G.peak.length) hold = [...G.peak];
    else if (fresh) hold = G.peak.map((v, i) => (v == null ? null : Math.max(v, (hold[i] ?? -200) - 1)));
    line(hold, cssVar('--series-a')); line(G.mean, cssVar('--series-b'), true);
    if (j.running && !j.checking && j.mhz > B.lo && j.mhz < B.hi) { g.fillStyle = cssVar('--accent'); g.fillRect(X(j.mhz) - 8 * d, bot + 1 * d, 16 * d, 2 * d); }
    if (!fresh) return;
    const wf = $('#an-wf', el), n = i1 - i0, wg = wf.getContext('2d');
    if (wf.width !== n || wf.dataset.b !== band) { wf.width = n; wf.height = 110; wf.dataset.b = band; }
    wg.drawImage(wf, 0, 0, n, 109, 0, 1, n, 109);
    const px = wg.createImageData(n, 1);
    for (let i = 0; i < n; i++) px.data.set([...colour(G.peak[i0 + i] == null ? 0 : (G.peak[i0 + i] - ref - 4) / 45), 255], i * 4);
    wg.putImageData(px, 0, 0);
  }

  function take(x) {
    const had = j;
    const full = 'sources' in x;
    j = full ? x : {...had, ...x};
    if (!j.running) j.checking = false;  // stopped half-way: a new check can start
    if (full) {
      const id = j.adapter || pick;
      r = read(j, feeds(), S.channels, {slot: word, low: lows()[id], gate: !isRx()});
      if (j.running && had.checking && !j.checking && j.checked && r.noise5 != null) {  // the check is done: remember this adapter's quietest
        const l = lows();
        if (l[id] == null || r.noise5 < l[id]) l[id] = r.noise5, store('low', l);
      }
    }
    render();
    draw(full && j.seq !== wfAt && !!j.running);
    if (full) wfAt = j.seq;
  }
  async function send(body) {
    busy = true; note = '';
    try { take(await post('/api/analyser', body)); } catch (e) { note = e.body?.error || '应用没有响应。'; }
    busy = false;
    render();
  }
  $('#an-go', el).onclick = async () => {
    const s = usedSlots().find(x => x.adapter === pick);
    if (!j.running && s && s.state === 'locked' && !await ask({title: `暂停 ${s.name}？`, text: `${esc(s.name)} 正在使用此网卡，信号分析器监听期间其画面会暂停。点「停止」或离开本页后会自动恢复。`, ok: '暂停并检测'})) return;
    hold = [];
    send({do: 'start', adapter: pick, band: 'check'});
  };
  $('#an-stop', el).onclick = () => send({do: 'stop'});
  $('#an-ad', el).onchange = e => { pick = e.target.value; store('adapter', pick); e.target.blur(); };
  $('#an-band', el).onclick = e => {
    const b = e.target.closest('[data-b]');
    if (!b) return;
    band = b.dataset.b;
    if (j.running && !j.checking) send({do: 'band', band});
    render(); draw(false);
  };
  $('#an-sp', el).onmousemove = e => {
    const B = BANDS[band], b = e.target.getBoundingClientRect(), m = B.lo + (e.clientX - b.left) / b.width * (B.hi - B.lo), G = j[B.grid];
    const v = G?.mean[Math.floor((m - G.lo) / G.cell)], ref = band === '2g' ? r?.noise24 : r?.noise5;
    $('#an-read', el).textContent = `${Math.round(m)} MHz` + (v != null ? ` · ${Math.max(0, Math.round(v - ref))} dB` : '');
  };
  $('#an-sp', el).onmouseleave = () => { $('#an-read', el).textContent = ''; };
  $('#an-save', el).onclick = () => {
    const l = store('spots') || [], quads = r.found.filter(s => s.own && VIDEO.includes(s.kind)).map(s => Math.max(s.db, s.db_b));
    let n = l.length + 1;
    while (l.some(s => s.name === `位置 ${n}`)) n++;
    l.push({name: `位置 ${n}`, adapter: adapterName(j.adapter || pick), clear: r.chans.filter(c => c.state === 'clear' || (c.mine && c.state === 'near')).length, of: r.chans.length, noise: r.noise5, quad: quads.length ? Math.max(...quads) : null});
    store('spots', l.slice(-20));
    spots();
    toast('已保存位置：移动网卡后再检测一次');
  };
  $('#an-clear', el).onclick = async () => { if (await ask({title: '清空已保存的位置？', ok: '清空列表'})) store('spots', []), spots(); };
  $('#an-spots', el).addEventListener('change', e => { const l = store('spots') || [], s = l[e.target.dataset.i]; if (s) s.name = e.target.value.trim() || s.name, store('spots', l); });
  $('#an-spots', el).addEventListener('keydown', e => { if (e.key === 'Enter') e.target.blur(); });
  $('#an-spots', el).addEventListener('focusout', () => setTimeout(() => alive && spots()));
  $('#an-spots', el).addEventListener('click', e => { const i = e.target.dataset.del; if (i === undefined) return; const l = store('spots') || []; l.splice(i, 1); store('spots', l); e.target.blur(); spots(); });
  const size = () => draw(false);
  addEventListener('resize', size);
  const off = onState(() => { render(); });
  const stop = every(400, async () => take(await get('/api/analyser?since=' + (j.seq || 0))), () => alive);
  render(); draw(false);
  return {unmount() { alive = false; off(); stop(); removeEventListener('resize', size); if (j.running) post('/api/analyser', {do: 'stop'}).catch(() => {}); }};
}
