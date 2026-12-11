/* Wafer sign-off page — vanilla JS, no build step. */
'use strict';

const ZONE_LABEL = ['左下区 0', '右下区 1', '左上区 2', '右上区 3'];
const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => Array.from(el.querySelectorAll(s));

function fmt(x, d = 4) {
  if (x === null || x === undefined || Number.isNaN(x)) return '—';
  return Number(x).toFixed(d);
}
function toast(msg, isErr = false) {
  const t = $('#toast');
  t.textContent = msg;
  t.className = 'toast show' + (isErr ? ' err' : '');
  clearTimeout(toast._t);
  toast._t = setTimeout(() => { t.className = 'toast'; }, 3600);
}
async function api(path, opts) {
  const res = await fetch(path, opts);
  let data = null;
  try { data = await res.json(); } catch (e) { /* non-json */ }
  if (!res.ok) {
    const msg = (data && data.error) ? data.error : `HTTP ${res.status}`;
    const err = new Error(msg);
    err.status = res.status; err.data = data;
    throw err;
  }
  return data;
}

/* ---------------- health ---------------- */
async function loadHealth() {
  const pill = $('#health-pill');
  try {
    const h = await api('/api/health');
    pill.textContent = '● 服务在线 · 求解器就绪';
    pill.className = 'pill ok';
    $('#active-pill').textContent = h.active_baseline ? `当前基线：${h.active_baseline}` : '当前基线：无';
  } catch (e) {
    pill.textContent = '● 服务不可达';
    pill.className = 'pill bad';
  }
}

/* ---------------- acceptance golden report ---------------- */
function heatColor(d) {
  const scale = 0.2;
  const t = Math.min(1, Math.abs(d) / scale);
  const a = 0.10 + 0.78 * t;
  return d >= 0 ? `rgba(224,83,61,${a.toFixed(3)})` : `rgba(31,111,235,${a.toFixed(3)})`;
}

function renderAcceptance(d) {
  const tbody = $('#accept-table tbody');
  tbody.innerHTML = '';
  const byName = {};
  (d.checks || []).forEach(c => { byName[c.metric] = c; });
  const g32 = d.grid32 || {}, g64 = d.grid64 || {};
  const check = n => byName[n] || { pass: false, actual: null };
  const rows = [
    {
      name: '基线最小 J 解', input: '(δ=0.2, M=14)',
      exp: '签核值 0.075',
      v32: fmt(g32.sign14, 4), v64: fmt(g64.sign14, 5), tol: '±5e-3',
      pass: check('sign(0.2,14)@64').pass,
    },
    {
      name: '工单 (k=3, e=0.35)', input: 'τ=0.8 · 跳闸右上区',
      exp: 'β* = 1.90',
      v32: fmt(g32.beta_k3, 3), v64: fmt(g64.beta_k3, 4), tol: '±0.03（细值 |Δ|<5e-3）',
      pass: check('beta(k=3,e=.35)@64').pass,
    },
    {
      name: '工单 (k=1, e=0.42)', input: 'τ=0.8 · 跳闸右下区',
      exp: 'β* = 2.59',
      v32: fmt(g32.beta_k1, 3), v64: fmt(g64.beta_k1, 4), tol: '±0.03（细值 |Δ|<5e-3）',
      pass: check('beta(k=1,e=.42)@64').pass,
    },
    {
      name: '基线闸门', input: '(δ=0.1, M=9.5)',
      exp: '驳回（最大芯差 > δ）',
      v32: `s32=${fmt(g32.sign95, 4)}`, v64: `s64=${fmt(g64.sign95, 5)} > 0.1`, tol: '裁决',
      pass: check('reject(0.1,9.5)@64').pass,
    },
    {
      name: '基线签核', input: '(δ=0.2, M=9.5)',
      exp: '签核值 0.115',
      v32: fmt(g32.sign95, 4), v64: fmt(g64.sign95, 5), tol: '±0.03',
      pass: check('sign(0.2,9.5)@64').pass,
    },
    {
      name: '9.5 下两工单', input: '同 (3,.35)/(1,.42)',
      exp: '全部弃片',
      v32: '—', v64: `k3=${check('scrap order k=3 @9.5').pass ? '弃' : '签'} / k1=${check('scrap order k=1 @9.5').pass ? '弃' : '签'}`,
      tol: '裁决',
      pass: check('scrap order k=3 @9.5').pass && check('scrap order k=1 @9.5').pass,
    },
    {
      name: '热收支差', input: '离散守恒',
      exp: '≤ 1e-7',
      v32: '—', v64: d.heat_balance_gap_max ? d.heat_balance_gap_max.toExponential(2) : '—',
      tol: '1e-7', pass: check('heat_balance_gap<=1e-7').pass,
    },
  ];
  for (const r of rows) {
    const tr = document.createElement('tr');
    tr.dataset.testid = 'accept-row';
    tr.innerHTML =
      `<td><strong>${r.name}</strong></td>` +
      `<td class="muted">${r.input}</td>` +
      `<td class="num">${r.exp}</td>` +
      `<td class="num">${r.v32}</td>` +
      `<td class="num" data-testid="accept-64">${r.v64}</td>` +
      `<td class="muted">${r.tol}</td>` +
      `<td>${r.pass ? '<span class="tag pass">PASS</span>' : '<span class="tag fail">FAIL</span>'}</td>`;
    tbody.appendChild(tr);
  }
  const badge = $('#accept-all-pass');
  if (d.all_pass) {
    badge.textContent = '✔ 金标准全部通过';
    badge.className = 'verdict-badge pass';
  } else {
    badge.textContent = '✘ 存在未通过项';
    badge.className = 'verdict-badge fail';
  }
  $('#accept-meta').textContent =
    `复算耗时 ${fmt(d.elapsed_ms, 2)} ms（仅场景编排，网格响应已缓存）· 32/64 双格展示，64 细判 · 紧公差 5e-3：${d['tight_5e-3_pass'] ? '通过' : '未过'}`;
  $('#accept-note').textContent =
    '页面所有数字均由后端求解器实时计算，非写死期望值；金标准列来自题面给定签核结果。';
}

async function loadAcceptance() {
  const badge = $('#accept-all-pass');
  badge.textContent = '复算中…';
  badge.className = 'verdict-badge';
  try {
    const d = await api('/api/acceptance');
    renderAcceptance(d);
  } catch (e) {
    badge.textContent = '验收复算失败';
    badge.className = 'verdict-badge fail';
    $('#accept-meta').textContent = e.message;
  }
}

/* ---------------- baseline ---------------- */
function renderHeatmap(dev) {
  const hm = $('#core-heatmap');
  if (!hm) return;
  hm.innerHTML = '';
  for (let b = 3; b >= 0; b--) {          // top row first (y up)
    for (let a = 0; a < 4; a++) {
      const c = b * 4 + a;
      const d = dev[c];
      const cell = document.createElement('div');
      cell.className = 'core-cell';
      cell.style.background = heatColor(d);
      cell.title = `芯 c=${c} (x${a},y${b})  ū−4=${fmt(d, 5)}`;
      cell.innerHTML = `<small>c${c}</small>${fmt(d, 3)}`;
      hm.appendChild(cell);
    }
  }
}

function renderQbars(q, M) {
  const box = $('#q-bars');
  box.innerHTML = '';
  q.forEach((qv, z) => {
    const row = document.createElement('div');
    row.className = 'qbar-row';
    row.innerHTML = `<span>${ZONE_LABEL[z]}</span>
      <span class="qbar-track"><span class="qbar-fill" style="width:${Math.max(0, Math.min(100, 100 * qv / M)).toFixed(1)}%"></span></span>
      <span class="num">${fmt(qv, 3)}</span>`;
    box.appendChild(row);
  });
}

function renderBaseline(d) {
  const acc = d.accepted;
  const f = d.fine, c32 = d.coarse;
  const area = $('#baseline-result');
  area.innerHTML = `
    <div style="display:flex;align-items:center;gap:12px;flex-wrap:wrap;margin-bottom:6px">
      <span class="tag ${acc ? 'sign' : 'reject'}" data-testid="baseline-verdict">
        ${acc ? '已签核 SIGN-OFF（细判 max|ū−4| ≤ δ）' : '驳回 REJECT（细判芯差超 δ，原基线保留）'}
      </span>
      <span class="muted">单号 ${d.id} · δ=${d.delta} · M=${d.M} · ${new Date(d.ts * 1000).toLocaleString('zh-CN')}</span>
    </div>
    <div class="metric-grid">
      <div class="metric"><div class="k">签核值 = max 芯差（64格）</div><div class="v ${acc ? 'good' : 'bad'}" data-testid="baseline-sign-value">${fmt(f.signed_value, 5)}</div></div>
      <div class="metric"><div class="k">32 格签核值（对照）</div><div class="v">${fmt(c32.signed_value, 5)}</div></div>
      <div class="metric"><div class="k">目标 J=∫_W(u−4)²</div><div class="v">${fmt(f.objective_J, 6)}</div></div>
      <div class="metric"><div class="k">J/|W|（均方）</div><div class="v">${fmt(f.objective_mean, 6)}</div></div>
      <div class="metric"><div class="k">热收支差（≤1e-7）</div><div class="v good" style="font-size:15px">${f.heat_balance_gap.toExponential(2)}</div></div>
      <div class="metric"><div class="k">CG 最大行残差</div><div class="v" style="font-size:15px">${f.row_residual.toExponential(2)}</div></div>
    </div>
    <div class="core-wrap">
      <div>
        <div class="heatmap" id="core-heatmap" data-testid="core-heatmap"></div>
        <p class="axis-note">16 芯偏差 ū−4（蓝偏冷 / 红偏热，色标 ±0.2）；行自下而上对应 y 芯行 0→3，列自左而右 x 芯列 0→3。</p>
      </div>
      <div class="qbars" id="q-bars"></div>
    </div>
    <div class="table-scroll" style="margin-top:10px">
      <table class="grid-table">
        <thead><tr><th>网格</th><th>签核值 max|ū−4|</th><th>J</th><th>热收支差</th><th>q0 左下</th><th>q1 右下</th><th>q2 左上</th><th>q3 右上</th></tr></thead>
        <tbody>
          <tr><td>32</td><td class="num">${fmt(c32.signed_value, 5)}</td><td class="num">${fmt(c32.objective_J, 6)}</td>
            <td class="num">${c32.heat_balance_gap.toExponential(2)}</td>
            ${c32.q.map(v => `<td class="num">${fmt(v, 3)}</td>`).join('')}</tr>
          <tr><td><strong>64 细判</strong></td><td class="num"><strong>${fmt(f.signed_value, 5)}</strong></td><td class="num">${fmt(f.objective_J, 6)}</td>
            <td class="num">${f.heat_balance_gap.toExponential(2)}</td>
            ${f.q.map(v => `<td class="num">${fmt(v, 3)}</td>`).join('')}</tr>
        </tbody>
      </table>
    </div>`;
  renderHeatmap(f.core_dev);
  renderQbars(f.q, d.M);
  loadState();
  loadRecords();
}

$('#baseline-form').addEventListener('submit', async (ev) => {
  ev.preventDefault();
  const delta = parseFloat($('#bl-delta').value);
  const M = parseFloat($('#bl-M').value);
  const btn = $('#baseline-submit') || $('#baseline-form button[type="submit"]');
  btn.disabled = true; btn.textContent = '求解中…';
  try {
    const d = await api('/api/baseline', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ delta, M }),
    });
    renderBaseline(d);
    toast(d.accepted ? `基线已签核：签核值 ${fmt(d.fine.signed_value, 4)}` : '细判超 δ，已驳回并保留原基线');
  } catch (e) {
    toast('基线请求被驳回：' + e.message, true);
  } finally {
    btn.disabled = false; btn.textContent = '签核求解';
  }
});
$$('[data-fill]').forEach(b => b.addEventListener('click', () => {
  const [d, M] = b.dataset.fill.split(',');
  $('#bl-delta').value = d; $('#bl-M').value = M;
}));

/* ---------------- orders ---------------- */
const ORDER_DEFAULTS = [
  { k: 3, tau: 0.8, e: 0.35 },
  { k: 1, tau: 0.8, e: 0.42 },
];
function orderRow(o = {}) {
  const tr = document.createElement('tr');
  tr.className = 'order-row';
  tr.innerHTML =
    `<td class="row-idx num"></td>` +
    `<td><div class="order-row-inputs">
       <select class="o-k" aria-label="跳闸区">
         ${ZONE_LABEL.map((z, i) => `<option value="${i}" ${o.k === i ? 'selected' : ''}>${z}</option>`).join('')}
       </select></div></td>` +
    `<td><input class="o-tau" type="number" min="0.001" max="2" step="0.01" value="${o.tau ?? 0.8}"></td>` +
    `<td><input class="o-e" type="number" min="0.001" step="0.01" value="${o.e ?? 0.35}"></td>` +
    `<td><button class="btn danger mini o-del" type="button">删除</button></td>`;
  $('.o-del', tr).addEventListener('click', () => {
    if ($$('#order-rows tr').length > 1) tr.remove();
    renumberOrders();
  });
  return tr;
}
function renumberOrders() {
  $$('#order-rows tr').forEach((tr, i) => { $('.row-idx', tr).textContent = i + 1; });
}
function resetOrderRows(list) {
  const tb = $('#order-rows');
  tb.innerHTML = '';
  list.forEach(o => tb.appendChild(orderRow(o)));
  renumberOrders();
}
$('#btn-add-order').addEventListener('click', () => {
  if ($$('#order-rows tr').length >= 8) { toast('工单最多 8 单', true); return; }
  $('#order-rows').appendChild(orderRow({ k: 0, tau: 0.8, e: 0.3 }));
  renumberOrders();
});
$('#btn-load-gold-orders').addEventListener('click', () => {
  resetOrderRows(ORDER_DEFAULTS);
  toast('已载入金标准两单：τ=0.8，(k=3,e=0.35)、(k=1,e=0.42)');
});

function renderOrders(d, reqOrders) {
  const box = $('#orders-result');
  const rows = d.orders.map((o, i) => {
    const f = o.fine, c = o.coarse;
    const signed = f.status === 'signed';
    const req = reqOrders[i] || {};
    return `<tr>
      <td class="num">${i + 1}</td>
      <td>${ZONE_LABEL[o.k]}<br><span class="muted">τ=${fmt(o.tau, 2)} · e=${fmt(o.e, 2)}</span></td>
      <td>${signed
        ? `<span class="tag sign">签补功 β*=${fmt(f.beta, 4)}</span>
           <br><span class="muted">64格 worst=${fmt(f.worst_dev, 4)} / e=${fmt(o.e, 2)}；β上限=${fmt(f.beta_cap, 3)}</span>`
        : `<span class="tag scrap">弃片（${f.reason || 'infeasible'}）</span>
           <br><span class="muted">区间 [${fmt(f.interval_lo, 3)}, ${fmt(f.interval_hi, 3)}]，cap=${fmt(f.beta_cap, 3)}</span>`}</td>
      <td class="num">${c.status === 'signed' ? fmt(c.beta, 4) : '弃片'}</td>
      <td class="num">${signed ? fmt(f.beta, 3) : '—'}</td>
    </tr>`;
  }).join('');
  box.innerHTML = `
    <div style="margin-bottom:8px">
      <span class="tag ${d.all_scrapped ? 'scrap' : 'sign'}" data-testid="orders-all-scrapped">
        ${d.all_scrapped ? '本批全部弃片（无可行 β）' : '本批存在可签补功工单'}
      </span>
      <span class="muted" style="margin-left:8px">依据基线 ${d.baseline_id}（M=${fmt(d.M, 2)}）· 单号 ${d.id}</span>
    </div>
    <div class="table-scroll">
      <table class="grid-table" data-testid="orders-result-table">
        <thead><tr><th>#</th><th>工单</th><th>64 格细判结论</th><th>32 格 β 对照</th><th>64 格 β（3位）</th></tr></thead>
        <tbody>${rows}</tbody>
      </table>
    </div>`;
}

$('#btn-run-orders').addEventListener('click', async () => {
  const rows = $$('#order-rows tr');
  if (rows.length === 0) { toast('请至少添加 1 张工单', true); return; }
  const orders = [];
  for (const tr of rows) {
    const k = parseInt($('.o-k', tr).value, 10);
    const tau = parseFloat($('.o-tau', tr).value);
    const e = parseFloat($('.o-e', tr).value);
    if (!(k >= 0 && k <= 3) || !(tau > 0 && tau <= 2) || !(e > 0)) {
      toast('工单参数越界：需 k∈0..3、0<τ≤2、e>0', true); return;
    }
    orders.push({ k, tau, e });
  }
  const btn = $('#btn-run-orders');
  btn.disabled = true; btn.textContent = '评估中…';
  try {
    const d = await api('/api/orders', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ orders }),
    });
    renderOrders(d, orders);
    toast(d.all_scrapped ? '本批工单全部弃片' : '工单评估完成，结果已签核');
    loadState(); loadRecords();
  } catch (e) {
    toast('工单请求被驳回：' + e.message, true);
  } finally {
    btn.disabled = false; btn.textContent = '评估工单';
  }
});

/* ---------------- records / state ---------------- */
async function loadState() {
  try {
    const s = await api('/api/state');
    $('#active-pill').textContent = s.active
      ? `当前基线：${s.active.id} (δ=${s.active.delta}, M=${s.active.M}, s64=${fmt(s.active.signed_value_64, 4)})`
      : '当前基线：无';
  } catch (e) { /* ignore */ }
}
function recordSummary(r) {
  if (r.kind === 'baseline') {
    return `δ=${r.delta}, M=${r.M} → ${r.accepted ? '签核 s64=' + fmt(r.fine && r.fine.signed_value, 4) : '驳回 s64=' + fmt(r.fine && r.fine.signed_value, 4)}`;
  }
  if (r.kind === 'orders') {
    return `${(r.orders || []).length} 单 · ${r.all_scrapped ? '全部弃片' : '含可签 β'} · 基线 ${r.baseline_id}`;
  }
  return r.kind || '';
}
async function loadRecords() {
  try {
    const d = await api('/api/records');
    const tb = $('#records-table tbody');
    tb.innerHTML = '';
    (d.records || []).slice().reverse().forEach(r => {
      const tr = document.createElement('tr');
      const kindLabel = r.kind === 'baseline' ? '基线签核' : r.kind === 'orders' ? '工单评估' : (r.kind || '');
      tr.innerHTML =
        `<td class="num">${r.ts ? new Date(r.ts * 1000).toLocaleString('zh-CN') : '—'}</td>` +
        `<td><span class="tag ${r.kind === 'baseline' ? (r.accepted ? 'sign' : 'reject') : (r.all_scrapped ? 'scrap' : 'sign')}">${kindLabel}</span></td>` +
        `<td class="num">${r.id || '—'}</td>` +
        `<td class="muted">${recordSummary(r)}</td>`;
      tb.appendChild(tr);
    });
  } catch (e) { /* ignore */ }
}
$('#btn-refresh-records').addEventListener('click', () => { loadState(); loadRecords(); toast('记录已刷新'); });
$('#btn-rerun-acceptance').addEventListener('click', loadAcceptance);

/* ---------------- init ---------------- */
resetOrderRows(ORDER_DEFAULTS);
loadHealth();
// Server injects a live-computed acceptance snapshot into index.html; render it
// immediately (e.g. for fast first paint / no-JS-adjacent embeds), then refresh.
(function renderBootstrap() {
  const tag = document.getElementById('acceptance-bootstrap');
  if (tag && tag.textContent && tag.textContent.trim() !== 'null') {
    try { renderAcceptance(JSON.parse(tag.textContent)); } catch (e) { /* fall through to fetch */ }
  }
})();
loadAcceptance();
loadState();
loadRecords();
setInterval(loadHealth, 15000);
