/* RelayQ — Evidence Explorer (relayq.frontend.v1) */
'use strict';

const PRIVATE_SAMPLE = '../../../samples/relayq_sample_app3b2.json';
const EDGE3C_SAMPLE = '../../../samples/relayq_sample_edge3c.json';
const JURY_SAMPLE = '../../jury/illustrative_sample_v3.json';

const AXIS_H = 30, LANE_H = 62, RIBBON_H = 56;
const TOTAL_H = AXIS_H + LANE_H * 4 + RIBBON_H; // 334px

const LANE_Y = {
  rq_synth: AXIS_H + LANE_H * 0.5,
  rq_admit: AXIS_H + LANE_H * 1.5,
  authority: AXIS_H + LANE_H * 2 + RIBBON_H * 0.5,
  rq_gate: AXIS_H + LANE_H * 2 + RIBBON_H + LANE_H * 0.5,
  rq_ctl: AXIS_H + LANE_H * 3 + RIBBON_H + LANE_H * 0.5
};

const ORIGIN_LABELS = {
  live: 'Console-mirrored',
  dump_only: 'Journal only',
  recovered: 'Recovered transition'
};

const GLOSSARY_TERMS = [
  { term: 'Admission', def: 'Freshness and replay validation performed by rq_admit before any command can be issued.' },
  { term: 'Authority lease', def: 'Time-bounded, connection-bound permission to command the virtual gate; expires if not renewed.' },
  { term: 'Virtual gate', def: 'Abstract S0/S1 software state machine (rq_gate); controls no physical equipment.' },
  { term: 'Assertion (CHECK)', def: 'On-target scenario check emitted by rq_ctl into the journal.' },
  { term: 'Epoch (e)', def: 'Process start counter within a run; increments each time a process restarts.' },
  { term: 'WAL', def: 'Write-Ahead Log in RAM-backed /dev/shmem used to recover committed but unpublished transitions.' },
  { term: 'Monotonic timestamp', def: 'Emulated guest CLOCK_MONOTONIC in nanoseconds; used for ordering, not performance benchmarking.' },
  { term: 'Console-mirrored (live)', def: 'Printed to the console during the recorded run; does not mean the browser is connected to live QNX.' },
  { term: 'Journal only (dump_only)', def: 'Saved in the authoritative journal file, but not printed to the console.' },
  { term: 'Recovered transition', def: 'Committed transition re-emitted once from the gate WAL after a gate restart.' }
];

const WALKTHROUGH_BASE = [
  { label: 'Full run', q: 'How did the full run behave?', headline: 'Full run: synthetic admission, expiring authority, and recovery', sub: 'Select any marker or row to inspect its causal chain.', match: () => true },
  { label: '1. Freshness', q: 'Can an old event be rejected?', headline: 'Freshness: stale events are rejected before commanding', sub: 'Expired or replayed events leave the watermark and gate unchanged.', match: r => ['EVENT_ADMITTED', 'EVENT_REJECTED', 'ADMIT_RECOVERY', 'ADMIT_ARMED', 'ADMIT_DISARMED'].includes(r.type) },
  { label: '2. Authority expiry', q: 'What happens when permission expires?', headline: 'Authority expiry: expired leases stop commands until granted again', sub: 'An armed admission process receives a fresh event requiring a state change while it holds no valid authority.', match: r => ['LEASE_GRANTED', 'LEASE_RENEWED', 'LEASE_EXPIRED', 'LEASE_RELEASED', 'LEASE_REVOKED_CLOSE', 'AUTHORITY_ACQUIRED', 'AUTHORITY_LOST', 'COMMAND_SUPPRESSED'].includes(r.type) },
  { label: '3. Deduplication', q: 'Can a repeated request avoid applying a change twice?', headline: 'Deduplication: retried commands return DUPLICATE without re-applying', sub: 'The gate checks previously executed command identities before the epoch fence.', match: r => ['COMMAND_RESULT', 'COMMAND_RETRY', 'OUTCOME', 'TRANSITION'].includes(r.type) },
  { label: '4. Recovery', q: 'What happens after a process restarts?', headline: 'Recovery: restarts restore watermarks and recover unpublished WAL commits', sub: 'Process restarts increment the epoch without double publication.', match: r => (r.src && r.src.origin !== 'live') || ['RECOVERY', 'ADMIT_RECOVERY', 'ADMIT_LOCKED', 'UNPROVENANCED_PUBLICATION'].includes(r.type) || (r.type === 'PROC_START' && r.e > 1) }
];

let doc = null, walkthrough = WALKTHROUGH_BASE, recordById = new Map(), leaseRegistry = new Map();
let selectedId = null, selectedLeaseId = null, selectedCheckName = null, activeLane = null;
let wtIndex = 0, originFilter = 'ALL', glossaryOpener = null;

async function init() {
  initTheme();
  const params = new URLSearchParams(window.location.search);
  const sel = document.getElementById('sampleSelect');
  // Public build: only datasets offered in the selector may load; anything else falls back to the synthetic demo.
  let fixture = params.get('fixture') || 'jury';
  if (!sel || ![...sel.options].some(o => o.value === fixture)) fixture = 'jury';
  if (sel) { sel.value = fixture; sel.onchange = () => loadSource(sel.value); }
  bindGlobalEvents();
  renderGlossary('');
  renderArchDiagram();
  await loadSource(fixture);

  const viewParam = params.get('view');
  if (viewParam === 'recorder' || params.has('wt') || params.has('select') || params.has('journal')) switchView('recorder');
  else if (viewParam === 'verification') switchView('verification');
  else if (viewParam === 'architecture') switchView('architecture');
  else switchView('overview');

  window.addEventListener('resize', () => { if (doc) renderTimeline(); });
}

function initTheme() {
  const sel = document.getElementById('themeSelect');
  const urlTheme = new URLSearchParams(window.location.search).get('theme');
  let saved = 'light';
  try { saved = localStorage.getItem('relayq_theme') || 'light'; } catch (e) {}
  const active = (urlTheme === 'light' || urlTheme === 'dark' || urlTheme === 'system') ? urlTheme : saved;
  if (sel) {
    sel.value = active;
    sel.onchange = () => applyTheme(sel.value);
  }
  window.matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => {
    if (sel && sel.value === 'system') applyTheme('system');
  });
}

function applyTheme(mode) {
  try { localStorage.setItem('relayq_theme', mode); } catch (e) {}
  const eff = mode === 'system'
    ? (window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light')
    : mode;
  document.documentElement.setAttribute('data-theme', eff);
  document.documentElement.style.colorScheme = eff;
}

function switchView(viewName) {
  document.querySelectorAll('.nav-tab').forEach(t => {
    const active = t.dataset.view === viewName;
    t.classList.toggle('active', active);
    if (active) t.setAttribute('aria-current', 'page'); else t.removeAttribute('aria-current');
  });
  document.querySelectorAll('.app-view').forEach(v => v.classList.toggle('active', v.id === `view-${viewName}`));
  const titles = { overview: 'Overview', recorder: 'Flight Recorder', verification: 'Verification', architecture: 'How it works' };
  document.title = `RelayQ · ${titles[viewName] || 'Explorer'}`;
  if (viewName === 'recorder' && doc) renderTimeline();
}

async function loadSource(sourceKey) {
  const useJury = sourceKey === 'jury';
  const url = useJury ? JURY_SAMPLE : sourceKey === 'edge3c' ? EDGE3C_SAMPLE : PRIVATE_SAMPLE;
  try {
    const res = await fetch(url);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const data = await res.json();
    loadDocument(data, useJury);
  } catch (err) {
    document.getElementById('scenarioHeadline').textContent = `Unable to load journal (${err.message})`;
    document.getElementById('verdictBadge').textContent = 'Not verified';
    document.getElementById('verdictBadge').className = 'verdict-status incomplete';
  }
}

function buildLeaseRegistry(records) {
  const reg = new Map();
  const ensure = (id) => {
    if (!reg.has(id)) reg.set(id, { id, grant: null, renewals: [], end: null, endReason: null, acq: null, lost: null, refs: [] });
    return reg.get(id);
  };
  records.forEach(r => {
    const d = r.d || {};
    if (d.lease && String(d.lease) !== '0') {
      const entry = ensure(String(d.lease));
      entry.refs.push(r.id);
      if (r.type === 'LEASE_GRANTED') entry.grant = r;
      else if (r.type === 'LEASE_RENEWED') entry.renewals.push(r);
      else if (['LEASE_EXPIRED', 'LEASE_RELEASED', 'LEASE_REVOKED_CLOSE'].includes(r.type) && !entry.end) {
        entry.end = r;
        entry.endReason = r.type;
      }
      else if (r.type === 'AUTHORITY_ACQUIRED') entry.acq = r;
      else if (r.type === 'AUTHORITY_LOST') entry.lost = r;
    }
    if (r.type === 'PROC_START' && r.p === 'rq_gate' && r.e > 1) {
      reg.forEach(entry => {
        if (entry.grant && !entry.end && entry.grant.e < r.e) {
          entry.end = r;
          entry.endReason = `gate restart e=${r.e}`;
        }
      });
    }
  });
  return reg;
}

function loadDocument(data, isIllustrative = false) {
  doc = data;
  recordById.clear();
  const recs = doc.records || [];
  recs.forEach((r, idx) => { r._seq = idx + 1; recordById.set(r.id, r); });
  leaseRegistry = buildLeaseRegistry(recs);
  selectedId = null; selectedLeaseId = null; selectedCheckName = null; activeLane = null; wtIndex = 0;

  originFilter = 'ALL';
  document.querySelectorAll('.filter-btn').forEach(b => b.classList.toggle('active', b.dataset.origin === 'ALL'));
  document.querySelectorAll('.rail-btn').forEach(b => b.classList.remove('active'));

  const isSynth = Boolean(doc.provenance && doc.provenance.synthetic === true) || isIllustrative;
  document.getElementById('modePill').textContent = isSynth ? 'Synthetic' : 'Recorded Replay';

  const assertionsCount = recs.filter(r => r.type === 'CHECK').length;
  document.getElementById('assertionsCount').textContent = assertionsCount;

  renderVerdictBadge(isSynth);
  renderOverview(isSynth);
  renderScenarioPills();
  renderVerificationPage(isSynth);

  const params = new URLSearchParams(window.location.search);
  const wtParam = parseInt(params.get('wt') || '0', 10);
  applyWalkthrough(Number.isFinite(wtParam) && wtParam >= 0 && wtParam < walkthrough.length ? wtParam : 0);
  renderOverviewContext(isSynth);
  renderJournal();

  if (params.get('journal') === 'collapsed') setJournalExpanded(false);
  const selParam = params.get('select');
  if (selParam && recordById.has(selParam)) selectRecord(selParam);
}

function renderOverview(illustrative) {
  const recs = doc.records || [];
  const v = doc.verdict || {};
  const runName = (doc.run && doc.run.scenario) || 'unknown';
  document.getElementById('ovViewingText').textContent = `Viewing: ${runName} · ${illustrative ? 'Synthetic demonstration fixture' : 'Recorded QNX 8.0 replay'}`;
  document.getElementById('whatRunShows').textContent = illustrative
    ? `Shows ${recs.length} synthetic records. Verifier result on synthetic data — not QNX execution (${v.result || 'Not verified'}).`
    : `Shows ${recs.length} recorded QNX 8.0 records with host-verifier verdict ${v.result || 'Not verified'}.`;

  // Scenario cards
  const scContainer = document.getElementById('overviewScenarios');
  scContainer.innerHTML = walkthrough.slice(1).map((step, idx) => {
    const count = recs.filter(step.match).length;
    return `<button class="sc-card" data-wt="${idx + 1}" type="button">
      <span class="sc-card-title">${escapeHtml(step.label)}</span>
      <span class="sc-card-q">${escapeHtml(step.q)}</span>
      <span class="sc-card-meta">${count} records · Open in recorder →</span>
    </button>`;
  }).join('');
  scContainer.querySelectorAll('.sc-card').forEach(btn => {
    btn.onclick = () => { switchView('recorder'); applyWalkthrough(parseInt(btn.dataset.wt, 10)); };
  });

  // Compact preview SVG & callouts
  const expRec = recs.find(r => r.type === 'LEASE_EXPIRED' || r.type === 'AUTHORITY_LOST');
  const supRec = recs.find(r => r.type === 'COMMAND_SUPPRESSED');
  const recRec = recs.find(r => r.type === 'TRANSITION_RECOVERED');
  const callouts = [
    expRec ? { label: `① Lease expired (#${expRec._seq})`, id: expRec.id } : null,
    supRec ? { label: `② Command suppressed (#${supRec._seq})`, id: supRec.id } : null,
    recRec ? { label: `③ WAL recovered (#${recRec._seq})`, id: recRec.id } : null
  ].filter(Boolean);

  const cWrap = document.getElementById('overviewCallouts');
  cWrap.innerHTML = callouts.map(c => `<button class="callout-btn" data-jump="${escapeHtml(c.id)}" type="button">${escapeHtml(c.label)}</button>`).join('');
  cWrap.querySelectorAll('.callout-btn').forEach(b => {
    b.onclick = () => { switchView('recorder'); selectRecord(b.dataset.jump); };
  });

  const svg = document.getElementById('overviewStripSvg');
  svg.setAttribute('viewBox', '0 0 560 150');
  svg.innerHTML = '';
  [30, 75, 120].forEach(y => svgEl(svg, 'line', { x1: 10, y1: y, x2: 550, y2: y, stroke: 'var(--border)', 'stroke-width': 1 }));
  svgEl(svg, 'rect', { x: 60, y: 63, width: 120, height: 24, rx: 2, fill: 'var(--cobalt-fill)', stroke: 'var(--cobalt-mark)', 'stroke-width': 1.5 });
  svgEl(svg, 'rect', { x: 230, y: 63, width: 160, height: 24, rx: 2, fill: 'var(--cobalt-fill)', stroke: 'var(--cobalt-mark)', 'stroke-width': 1.5 });
  svgEl(svg, 'line', { x1: 390, y1: 58, x2: 390, y2: 92, stroke: 'var(--vermilion-mark)', 'stroke-width': 2.5 });
  svgEl(svg, 'rect', { x: 450, y: 114, width: 12, height: 12, fill: 'var(--ochre-mark)' });
}

function renderVerdictBadge(isIllustrative = false) {
  const badge = document.getElementById('verdictBadge');
  const v = doc.verdict || {};
  const result = v.result || 'Not verified';
  const checks = v.checks ? Object.values(v.checks) : [];
  const passCount = checks.filter(c => c.result === 'PASS').length;
  const isSynth = Boolean(doc && doc.provenance && doc.provenance.synthetic === true) || isIllustrative;
  badge.textContent = checks.length > 0
    ? `${isSynth ? 'Synthetic ' : ''}${result} · ${passCount}/${checks.length}`
    : `${isSynth ? 'Synthetic ' : ''}${result}`;
  badge.className = 'verdict-status';
  if (result === 'FAIL') badge.classList.add('fail');
  else if (result !== 'PASS') badge.classList.add('incomplete');
}

function renderScenarioPills() {
  const container = document.getElementById('scenarioPills');
  const recs = doc.records || [];
  container.innerHTML = walkthrough.map((step, i) => {
    const count = i === 0 ? recs.length : recs.filter(step.match).length;
    return `<button class="sc-pill ${i === wtIndex ? 'active' : ''}" role="tab" aria-selected="${i === wtIndex}" data-wt="${i}" type="button" ${count === 0 ? 'disabled title="No matching records"' : ''}>${escapeHtml(step.label)}</button>`;
  }).join('');
  container.querySelectorAll('.sc-pill').forEach(btn => {
    btn.onclick = () => applyWalkthrough(parseInt(btn.dataset.wt, 10));
  });
}

function applyWalkthrough(idx) {
  wtIndex = idx;
  const step = walkthrough[wtIndex];
  document.getElementById('scenarioHeadline').textContent = step.headline;
  let subText = step.sub;
  if (wtIndex === 2) {
    const expLease = [...leaseRegistry.values()].find(e => e.grant && e.end && e.end.type === 'LEASE_EXPIRED');
    if (expLease) {
      const grantToExp = (BigInt(expLease.end.t) - BigInt(expLease.grant.t)).toString();
      const termMs = expLease.grant.d && expLease.grant.d.term_ms ? `${expLease.grant.d.term_ms} ms` : 'unknown term';
      const renCount = expLease.renewals.length;
      const lastRen = renCount > 0 ? expLease.renewals[renCount - 1] : null;
      const renToExp = lastRen ? (BigInt(expLease.end.t) - BigInt(lastRen.t)).toString() : null;
      subText = `Lease …${expLease.id.slice(-4)}: grant→expiry ${formatNs(grantToExp)}, ${renCount} renewal(s)${renToExp ? `, last renewal→expiry ${formatNs(renToExp)}` : ''}, term ${termMs} (synthetic).`;
    }
  }
  document.getElementById('scenarioSub').textContent = subText;
  document.querySelectorAll('.sc-pill').forEach((p, i) => {
    p.classList.toggle('active', i === wtIndex);
    p.setAttribute('aria-selected', String(i === wtIndex));
  });
  const prevBtn = document.getElementById('wtPrev');
  const nextBtn = document.getElementById('wtNext');
  prevBtn.hidden = wtIndex === 0;
  nextBtn.textContent = wtIndex === walkthrough.length - 1 ? 'Verification ›' : 'Next ›';
  renderTimeline();
  renderJournal();
}

function renderOverviewContext(illustrative) {
  document.getElementById('panelTitle').textContent = 'Run summary';
  document.getElementById('clearSelectionBtn').hidden = true;
  const v = doc.verdict || {};
  const checks = v.checks ? Object.entries(v.checks) : [];
  const passCount = checks.filter(([, info]) => info.result === 'PASS').length;
  const verdictStr = v.result || 'Not verified';
  const verdictCls = verdictStr === 'PASS' ? 'st-pass' : verdictStr === 'FAIL' ? 'st-fail' : 'st-inc';
  const recs = doc.records || [];

  const checksHtml = checks.length === 0
    ? '<div class="check-row"><span class="check-name">No verification checks present</span><span class="check-status st-inc">Not verified</span></div>'
    : checks.map(([name, info]) => {
        const cls = info.result === 'PASS' ? 'st-pass' : info.result === 'FAIL' ? 'st-fail' : 'st-inc';
        return `<div class="check-row" title="${escapeHtml(info.detail || '')}"><span class="check-name">${escapeHtml(name)}</span><span class="check-status ${cls}">${escapeHtml(info.result || 'Not verified')}</span></div>`;
      }).join('');

  document.getElementById('contextBody').innerHTML = `
    <div class="ctx-section">
      <div class="ctx-sec-title">Verification</div>
      <div class="ctx-kv"><span class="ctx-k">Verdict</span><span class="ctx-v ${verdictCls}" style="font-weight:700;font-size:15px;">${escapeHtml(verdictStr)} · ${passCount}/${checks.length}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Basis</span><span class="ctx-v">${illustrative ? 'Verifier result on synthetic data — not QNX execution.' : 'Host verifier'}</span></div>
    </div>
    <div class="ctx-section">
      <div class="ctx-sec-title">Checks (${checks.length})</div>
      <div class="checks-scroll">${checksHtml}</div>
    </div>
    <div class="ctx-section">
      <div class="ctx-sec-title">Source</div>
      <div class="ctx-kv"><span class="ctx-k">Records</span><span class="ctx-v">${recs.length}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Capture</span><span class="ctx-v">${escapeHtml((doc.provenance && doc.provenance.capture_file) || '—')}</span></div>
    </div>
  `;
}

function renderVerificationPage(illustrative) {
  const v = doc.verdict || {};
  const checks = v.checks ? Object.entries(v.checks) : [];
  const checkRecs = (doc.records || []).filter(r => r.type === 'CHECK');
  const checkNamesSet = new Set(checkRecs.map(r => r.d && r.d.name).filter(Boolean));
  const targetAssertions = checks.filter(([k]) => checkNamesSet.has(k));
  const verifierRules = checks.filter(([k]) => !checkNamesSet.has(k));

  const segs = checks.map(([name, info]) => {
    const cls = info.result === 'FAIL' ? 'fail' : info.result !== 'PASS' ? 'inc' : '';
    return `<span class="seg-item ${cls}" title="${escapeHtml(name)}: ${escapeHtml(info.result)}"></span>`;
  }).join('');

  const renderGroup = (title, items) => `
    <div class="ctx-section">
      <div class="ctx-sec-title">${title} (${items.length})</div>
      ${items.map(([name, info]) => {
        const cls = info.result === 'PASS' ? 'st-pass' : info.result === 'FAIL' ? 'st-fail' : 'st-inc';
        const matches = checkRecs.filter(r => r.d && r.d.name === name);
        const link = matches.length
          ? matches.map(m => `<button class="ref-btn" data-jump="${escapeHtml(m.id)}" type="button">#${m._seq}</button>`).join(' ')
          : 'Host rule';
        return `<div class="ctx-kv" style="grid-template-columns:220px 64px 1fr 70px;">
          <span class="ctx-v" style="font-weight:600;">${escapeHtml(name)}</span>
          <span class="check-status ${cls}" style="text-align:left;">${escapeHtml(info.result || 'Not verified')}</span>
          <span class="ctx-k">${escapeHtml(info.detail || '—')}</span>
          <span>${link}</span>
        </div>`;
      }).join('') || '<p class="ctx-k">None present.</p>'}
    </div>
  `;

  document.getElementById('verificationPageBody').innerHTML = `
    <div class="verif-main">
      <h1 class="page-title">Verification: ${escapeHtml(v.result || 'Not verified')}</h1>
      <p class="page-lead">${illustrative ? 'Verifier result on synthetic data — not QNX execution.' : 'Produced by host-side rq_verify.py.'} ${checks.length} checks: ${verifierRules.length} host-side rules, ${targetAssertions.length} on-target assertions.</p>
      <div class="seg-bar">${segs}</div>
      ${(v.fail && v.fail.length) ? `<div class="ctx-section"><div class="ctx-sec-title">Failure reasons (verbatim)</div>${v.fail.map(f => `<div class="ctx-v st-fail">${escapeHtml(f)}</div>`).join('')}</div>` : ''}
      ${(v.incomplete && v.incomplete.length) ? `<div class="ctx-section"><div class="ctx-sec-title">Incomplete reasons (verbatim)</div>${v.incomplete.map(f => `<div class="ctx-v st-inc">${escapeHtml(f)}</div>`).join('')}</div>` : ''}
      ${renderGroup('Host-side verifier rules', verifierRules)}
      ${renderGroup('On-target assertions', targetAssertions)}
    </div>
    <aside class="verif-detail">
      <div class="ctx-sec-title">Verification provenance</div>
      <div class="ctx-kv"><span class="ctx-k">Verdict</span><span class="ctx-v">${escapeHtml(v.result || 'Not verified')}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Verifier SHA</span><span class="ctx-v">${escapeHtml((doc.provenance && doc.provenance.verifier_sha256) || '—')}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Capture SHA</span><span class="ctx-v">${escapeHtml((doc.provenance && doc.provenance.capture_sha256) || '—')}</span></div>
      ${illustrative ? `<div class="ctx-section" style="margin-top:12px;"><div class="ctx-sec-title">Documented V3 Profiles</div><div class="ctx-k">app_rules: PASS (5/5)<br>app3b2: 7/7 host rules pass, overall INCOMPLETE (11 on-target assertions absent)<br>transitions: PASS</div></div>` : ''}
    </aside>
  `;
  document.getElementById('verificationPageBody').querySelectorAll('[data-jump]').forEach(btn => {
    btn.onclick = () => { switchView('recorder'); selectRecord(btn.dataset.jump); };
  });
}

function renderRecordContext(r) {
  document.getElementById('panelTitle').textContent = `Record #${r._seq} · ${r.id}`;
  document.getElementById('clearSelectionBtn').hidden = false;
  const refsHtml = (r.refs && r.refs.length)
    ? r.refs.map(id => `<button class="ref-btn" data-ref="${escapeHtml(id)}" type="button">${escapeHtml(id)}</button>`).join(', ')
    : '—';
  const origRaw = (r.src && r.src.origin) || 'live';
  const origLabel = ORIGIN_LABELS[origRaw] || origRaw;

  const dHtml = Object.entries(r.d || {}).map(([k, v]) => {
    const val = (v && typeof v === 'object') ? JSON.stringify(v) : String(v);
    return `<div class="ctx-kv"><span class="ctx-k">${escapeHtml(k)}</span><span class="ctx-v">${escapeHtml(val)}</span></div>`;
  }).join('');

  const leaseRef = r.d && r.d.lease ? String(r.d.lease) : null;
  const leaseEntry = leaseRef ? leaseRegistry.get(leaseRef) : null;
  const missingGrantNote = (leaseRef && (!leaseEntry || !leaseEntry.grant))
    ? `<div class="ctx-kv"><span class="ctx-k">Data note</span><span class="ctx-v">Grant for lease ${escapeHtml(leaseRef)} not in this record set.</span></div>`
    : '';

  document.getElementById('contextBody').innerHTML = `
    <div class="ctx-section">
      <div class="ctx-sec-title">${escapeHtml(r.type)}</div>
      <div class="ctx-kv"><span class="ctx-k">Process</span><span class="ctx-v">${escapeHtml(r.p)} (e=${r.e}, s=${r.s})</span></div>
      <div class="ctx-kv"><span class="ctx-k">Monotonic time</span><span class="ctx-v">${formatNs(r.t)}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Origin</span><span class="ctx-v">${escapeHtml(origLabel)} (${escapeHtml(origRaw)})</span></div>
      <div class="ctx-kv"><span class="ctx-k">Console visible</span><span class="ctx-v">${r.src && r.src.mirrored ? 'true' : 'false'}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Causal refs</span><span class="ctx-v">${refsHtml}</span></div>
      ${missingGrantNote}
    </div>
    <div class="ctx-section">
      <div class="ctx-sec-title">Payload fields</div>
      ${dHtml || '<div class="ctx-kv"><span class="ctx-k">Empty</span><span class="ctx-v">—</span></div>'}
    </div>
  `;
  document.getElementById('contextBody').querySelectorAll('.ref-btn').forEach(btn => {
    btn.onclick = () => selectRecord(btn.dataset.ref);
  });
}

function renderLeaseContext(entry) {
  document.getElementById('panelTitle').textContent = `Lease …${entry.id.slice(-4)}`;
  document.getElementById('clearSelectionBtn').hidden = false;
  const isGateExit = entry.endReason && entry.endReason.startsWith('gate restart');
  const heldNs = (entry.grant && entry.end && !isGateExit) ? (BigInt(entry.end.t) - BigInt(entry.grant.t)).toString() : null;
  const conn = (entry.grant && entry.grant.d && entry.grant.d.conn) ? String(entry.grant.d.conn) : '';
  const holder = conn === '1' ? 'rq_ctl (conn 1)' : (entry.grant && entry.grant.d && entry.grant.d.principal !== undefined) ? `principal ${entry.grant.d.principal} (conn ${conn || '?'})` : 'unknown';
  document.getElementById('contextBody').innerHTML = `
    <div class="ctx-section">
      <div class="ctx-sec-title">Authority lease</div>
      <div class="ctx-kv"><span class="ctx-k">Full lease ID</span><span class="ctx-v">${escapeHtml(entry.id)}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Holder</span><span class="ctx-v">${escapeHtml(holder)}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Grant</span><span class="ctx-v">${entry.grant ? `<button class="ref-btn" data-ref="${escapeHtml(entry.grant.id)}" type="button">${escapeHtml(entry.grant.id)}</button>` : 'Grant not in this record set'}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Renewals</span><span class="ctx-v">${entry.renewals.length} recorded</span></div>
      <div class="ctx-kv"><span class="ctx-k">Ending</span><span class="ctx-v">${isGateExit ? 'Ended by gate exit; exact termination time not recorded.' : entry.end ? `<button class="ref-btn" data-ref="${escapeHtml(entry.end.id)}" type="button">${escapeHtml(entry.end.id)} (${escapeHtml(entry.endReason)})</button>` : 'No ending record'}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Held (observed)</span><span class="ctx-v">${heldNs ? formatNs(heldNs) : '—'}</span></div>
      <div class="ctx-kv"><span class="ctx-k">Term (configured)</span><span class="ctx-v">${entry.grant && entry.grant.d.term_ms ? entry.grant.d.term_ms + ' ms' : '—'}</span></div>
    </div>
  `;
  document.getElementById('contextBody').querySelectorAll('.ref-btn').forEach(btn => {
    btn.onclick = () => selectRecord(btn.dataset.ref);
  });
}

function renderTimeline() {
  const svg = document.getElementById('flightSvg');
  const container = document.getElementById('svgContainer');
  const records = doc.records || [];
  const availW = Math.max(760, container.clientWidth || 940);
  const padX = 28;
  const stepX = records.length <= 40 && records.length > 1 ? Math.max(22, (availW - padX * 2) / (records.length - 1)) : 24;
  const width = records.length <= 40 ? availW : Math.max(availW, padX * 2 + (records.length - 1) * stepX);

  svg.setAttribute('width', width);
  svg.setAttribute('height', TOTAL_H);
  svg.innerHTML = '';
  document.getElementById('axisNote').textContent = `Seq #1…#${records.length} (not time-scaled)`;
  document.getElementById('axisNote').title = `Sequence #1…#${records.length} (not proportional to elapsed time)`;

  svgEl(svg, 'line', { x1: 0, y1: AXIS_H, x2: width, y2: AXIS_H, stroke: 'var(--border)', 'stroke-width': 1 });
  svgEl(svg, 'rect', { x: 0, y: AXIS_H + LANE_H * 2, width, height: RIBBON_H, fill: 'var(--lane-hl)' });
  [AXIS_H + LANE_H, AXIS_H + LANE_H * 2, AXIS_H + LANE_H * 2 + RIBBON_H, AXIS_H + LANE_H * 3 + RIBBON_H, TOTAL_H].forEach(y => {
    svgEl(svg, 'line', { x1: 0, y1: y, x2: width, y2: y, stroke: 'var(--border)', 'stroke-width': 1 });
  });

  const xById = new Map();
  records.forEach((r, i) => {
    const x = padX + i * stepX;
    xById.set(r.id, x);
    if ((i % 5 === 0 && i < records.length - 2) || i === records.length - 1) {
      svgEl(svg, 'line', { x1: x, y1: AXIS_H - 6, x2: x, y2: AXIS_H, stroke: 'var(--text-tertiary)', 'stroke-width': 1 });
      const t = svgEl(svg, 'text', { x: i === records.length - 1 ? x - 4 : x + 3, y: 19, 'text-anchor': i === records.length - 1 ? 'end' : 'start', fill: 'var(--text-secondary)', 'font-family': 'IBM Plex Mono, monospace', 'font-size': 10 });
      t.textContent = `#${r._seq}`;
    }
  });

  const matcher = walkthrough[wtIndex].match;
  const labelsLayer = [];
  const focusAuth = (wtIndex === 0 || wtIndex === 2) && (!activeLane || activeLane === 'authority');
  const ribTop = AXIS_H + LANE_H * 2 + 14, ribH = 28;

  // Gate-record-based Lease Registry rendering
  leaseRegistry.forEach(entry => {
    if (!entry.grant) return; // Never invent interval without grant
    const x1 = xById.get(entry.grant.id);
    const x2 = entry.end ? xById.get(entry.end.id) : width - 16;
    const w = Math.max(6, x2 - x1);
    const ribG = svgEl(svg, 'g', { opacity: focusAuth ? '1' : '0.2', style: 'cursor:pointer' });
    svgEl(ribG, 'rect', { x: x1, y: ribTop, width: w, height: ribH, rx: 2, fill: 'var(--cobalt-fill)' });
    svgEl(ribG, 'line', { x1, y1: ribTop, x2: x1 + w, y2: ribTop, stroke: 'var(--cobalt-mark)', 'stroke-width': 2 });
    if (w > 34) labelsLayer.push({ x: x1 + 6, y: ribTop + 18, text: `…${entry.id.slice(-4)}`, fill: 'var(--cobalt-text)', anchor: 'start', opacity: focusAuth ? 1 : 0 });
    if (entry.end && entry.end.type === 'LEASE_EXPIRED') {
      svgEl(ribG, 'line', { x1: x2, y1: ribTop - 6, x2: x2, y2: ribTop + ribH + 6, stroke: 'var(--vermilion-mark)', 'stroke-width': 2.5 });
      labelsLayer.push({ x: x2 + 4, y: ribTop - 2, text: 'Expired', fill: 'var(--vermilion-text)', anchor: 'start', opacity: focusAuth ? 1 : 0 });
    }
    ribG.onclick = () => { selectedLeaseId = entry.id; renderLeaseContext(entry); };
  });

  // Restart boundaries
  records.forEach(r => {
    if (r.type === 'PROC_START' && r.e > 1) {
      const x = xById.get(r.id);
      svgEl(svg, 'line', { x1: x, y1: AXIS_H, x2: x, y2: TOTAL_H, stroke: 'var(--ochre-mark)', 'stroke-width': 1.5, 'stroke-dasharray': '4,3' });
      const nearRight = x > width - 120;
      labelsLayer.push({ x: nearRight ? x - 4 : x + 4, y: AXIS_H + 13, text: `${r.p} restart · e=${r.e}`, fill: 'var(--ochre-text)', anchor: nearRight ? 'end' : 'start', opacity: 1 });
    }
  });

  // Causal edges
  records.forEach(r => {
    if (!Array.isArray(r.refs) || !LANE_Y[r.p]) return;
    const x2 = xById.get(r.id), y2 = LANE_Y[r.p];
    const active = matcher(r) && (!activeLane || r.p === activeLane);
    r.refs.forEach(refId => {
      const refR = recordById.get(refId);
      if (refR && xById.has(refId) && LANE_Y[refR.p]) {
        svgEl(svg, 'line', { x1: xById.get(refId), y1: LANE_Y[refR.p], x2, y2, stroke: active ? 'var(--link-line)' : 'var(--faded-link)', 'stroke-width': active ? 1.2 : 1 });
      }
    });
  });

  // Nodes
  records.forEach(r => {
    const x = xById.get(r.id), y = LANE_Y[r.p] || LANE_Y.rq_synth;
    const active = matcher(r) && (!activeLane || r.p === activeLane);
    const isSel = r.id === selectedId;
    const isDump = r.src && r.src.origin === 'dump_only';

    let col = 'var(--mark-event)';
    if (r.src && r.src.origin === 'recovered') col = 'var(--ochre-mark)';
    else if (['ADMIT_DISARMED', 'ADMIT_LOCKED', 'UNPROVENANCED_PUBLICATION'].includes(r.type)) col = 'var(--ochre-mark)';
    else if (r.type.includes('REJECTED') || r.type === 'AUTHORITY_LOST' || r.type === 'LEASE_EXPIRED' || r.type === 'COMMAND_SUPPRESSED') col = 'var(--vermilion-mark)';
    else if (r.type === 'AUTHORITY_ACQUIRED' || r.type === 'LEASE_GRANTED') col = 'var(--cobalt-mark)';

    if (isSel) {
      svgEl(svg, 'line', { x1: x, y1: AXIS_H, x2: x, y2: TOTAL_H, stroke: 'var(--text-tertiary)', 'stroke-width': 1, 'stroke-dasharray': '2,2' });
      svgEl(svg, 'circle', { cx: x, cy: y, r: 9, fill: 'none', stroke: 'var(--text-primary)', 'stroke-width': 1.8 });
    }

    const g = svgEl(svg, 'g', { opacity: active || isSel ? '1' : '0.22', style: 'cursor:pointer', tabindex: '0', 'aria-label': `Record #${r._seq} ${r.type}` });
    if (r.type === 'TRANSITION' || r.type === 'TRANSITION_RECOVERED') {
      svgEl(g, 'rect', { x: x - 4.5, y: y - 4.5, width: 9, height: 9, fill: isDump ? 'var(--surface)' : col, stroke: isDump ? 'var(--mark-event)' : 'var(--surface)', 'stroke-width': isDump ? 1.8 : 1.5 });
      if (active && (r.type === 'TRANSITION_RECOVERED' || isDump)) {
        labelsLayer.push({ x, y: y - 10, text: isDump ? 'Journal only' : 'WAL recovery', fill: isDump ? 'var(--text-primary)' : 'var(--ochre-text)', anchor: 'middle', opacity: 1 });
      }
    } else if (r.type === 'CHECK') {
      svgEl(g, 'polygon', { points: `${x},${y - 5.5} ${x + 5},${y} ${x},${y + 5.5} ${x - 5},${y}`, fill: 'var(--text-secondary)' });
    } else {
      svgEl(g, 'circle', { cx: x, cy: y, r: isSel ? 5.5 : 4, fill: col, stroke: 'var(--surface)', 'stroke-width': 1 });
    }
    g.onclick = () => selectRecord(r.id);
    g.onkeydown = (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); selectRecord(r.id); } };
  });

  labelsLayer.forEach(l => {
    if (l.opacity === 0) return;
    const t = svgEl(svg, 'text', { x: l.x, y: l.y, 'text-anchor': l.anchor, fill: l.fill, 'font-family': 'IBM Plex Mono, monospace', 'font-size': 10, 'font-weight': 600, 'paint-order': 'stroke', stroke: 'var(--surface)', 'stroke-width': 3, 'stroke-linejoin': 'round' });
    t.textContent = l.text;
  });

  // Scroll chart horizontally to selected record or first active chapter record
  if (selectedId && xById.has(selectedId)) {
    const sx = xById.get(selectedId);
    container.scrollLeft = Math.max(0, sx - container.clientWidth / 2);
  } else if (wtIndex > 0) {
    const firstActive = records.find(r => matcher(r));
    if (firstActive && xById.has(firstActive.id)) {
      container.scrollLeft = Math.max(0, xById.get(firstActive.id) - container.clientWidth / 3);
    }
  }
}

function renderJournal() {
  const matcher = walkthrough[wtIndex].match;
  const rows = (doc.records || []).filter(r => {
    if (originFilter !== 'ALL' && (!r.src || r.src.origin !== originFilter)) return false;
    if (activeLane && activeLane !== 'authority' && r.p !== activeLane) return false;
    return matcher(r);
  });

  document.getElementById('journalCount').textContent = `(${rows.length})`;
  const tbody = document.getElementById('journalBody');
  tbody.innerHTML = '';

  if (rows.length === 0) {
    const tr = document.createElement('tr');
    tr.innerHTML = `<td colspan="7" class="empty-cell">No records match this filter. <button id="showAllBtn" class="btn-link" type="button">Show all records</button></td>`;
    tbody.appendChild(tr);
    document.getElementById('showAllBtn').onclick = () => {
      originFilter = 'ALL'; activeLane = null;
      document.querySelectorAll('.filter-btn').forEach(b => b.classList.toggle('active', b.dataset.origin === 'ALL'));
      document.querySelectorAll('.rail-btn').forEach(b => b.classList.remove('active'));
      applyWalkthrough(0);
    };
    return;
  }

  rows.forEach(r => {
    const tr = document.createElement('tr');
    if (r.id === selectedId) tr.classList.add('selected');
    const origRaw = (r.src && r.src.origin) || 'live';
    const origLabel = ORIGIN_LABELS[origRaw] || origRaw;
    tr.innerHTML = `
      <td class="mono-cell">#${r._seq}</td>
      <td class="mono-cell">${escapeHtml(r.id)}</td>
      <td class="mono-cell">${escapeHtml(formatNs(r.t))}</td>
      <td>${escapeHtml(r.p)}</td>
      <td><strong>${escapeHtml(r.type)}</strong></td>
      <td>${escapeHtml(origLabel)}</td>
      <td>${escapeHtml(summarize(r))}</td>
    `;
    tr.onclick = () => selectRecord(r.id);
    tbody.appendChild(tr);
  });
}

function selectRecord(id) {
  selectedId = id;
  const r = recordById.get(id);
  if (!r) return;
  renderRecordContext(r);
  renderTimeline();
  renderJournal();
  requestAnimationFrame(() => {
    const selRow = document.querySelector('#journalBody tr.selected');
    if (selRow) selRow.scrollIntoView({ block: 'center' });
  });
}

function summarize(r) {
  const d = r.d || {};
  if (r.type === 'COMMAND_RETRY' && d.gate_outcome === 'DUPLICATE') return `Already applied as transition ${d.tid || '?'} (DUPLICATE)`;
  if (r.type === 'TRANSITION' || r.type === 'TRANSITION_RECOVERED') return `${d.op || ''} (${d.from || ''} → ${d.to || ''}) tid=${d.tid || ''}`;
  if (r.type === 'EVENT_REJECTED') return `Rejected: ${d.code || ''}`;
  if (r.type === 'AUTHORITY_LOST') return `Lease ${d.lease || ''} lost (${d.reason || ''})`;
  if (r.type === 'CHECK') return `${d.name || ''}: ${d.result || ''}`;
  return Object.entries(d).slice(0, 3).map(([k, v]) => `${k}=${v}`).join(' · ');
}

function formatNs(nsStr) {
  return String(nsStr).replace(/\B(?=(\d{3})+(?!\d))/g, ',') + ' ns';
}

function setJournalExpanded(expanded) {
  const drawer = document.getElementById('journalDrawer');
  const btn = document.getElementById('toggleJournalBtn');
  drawer.classList.toggle('collapsed', !expanded);
  btn.setAttribute('aria-expanded', String(expanded));
  document.getElementById('drawerChevron').textContent = expanded ? '▾' : '▸';
}

function renderGlossary(q) {
  const list = document.getElementById('glossaryList');
  const filtered = GLOSSARY_TERMS.filter(item => item.term.toLowerCase().includes(q) || item.def.toLowerCase().includes(q));
  list.innerHTML = filtered.map(item => `<dt>${escapeHtml(item.term)}</dt><dd>${escapeHtml(item.def)}</dd>`).join('');
}

function renderArchDiagram() {
  const svg = document.getElementById('archSvg');
  svg.innerHTML = `
    <rect x="10" y="10" width="590" height="230" rx="4" fill="var(--canvas)" stroke="var(--border)" />
    <text x="24" y="30" fill="var(--text-secondary)" font-size="11" font-weight="600">QNX 8.0 TARGET (QEMU GUEST)</text>
    <rect x="24" y="50" width="110" height="46" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="79" y="77" text-anchor="middle" fill="var(--text-primary)" font-size="12" font-weight="600">rq_synth</text>
    <line x1="134" y1="73" x2="184" y2="73" stroke="var(--link-line)" stroke-width="1.5" />
    <text x="159" y="66" text-anchor="middle" fill="var(--text-tertiary)" font-size="9">MsgSend</text>
    <rect x="184" y="50" width="130" height="46" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="249" y="77" text-anchor="middle" fill="var(--text-primary)" font-size="12" font-weight="600">rq_admit</text>
    <line x1="314" y1="73" x2="414" y2="73" stroke="var(--cobalt-mark)" stroke-width="4" />
    <text x="364" y="64" text-anchor="middle" fill="var(--cobalt-text)" font-size="9" font-weight="600">Authority (devctl)</text>
    <rect x="414" y="50" width="166" height="46" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="497" y="77" text-anchor="middle" fill="var(--text-primary)" font-size="12" font-weight="600">rq_gate (resmgr)</text>
    <rect x="24" y="124" width="110" height="42" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="79" y="149" text-anchor="middle" fill="var(--text-primary)" font-size="11" font-weight="600">rq_ctl (CHECK)</text>
    <rect x="184" y="124" width="130" height="42" rx="3" fill="var(--ochre-soft)" stroke="var(--ochre-mark)" />
    <text x="249" y="149" text-anchor="middle" fill="var(--ochre-text)" font-size="10">A/B ckpt (/dev/shmem)</text>
    <rect x="414" y="124" width="166" height="42" rx="3" fill="var(--ochre-soft)" stroke="var(--ochre-mark)" />
    <text x="497" y="149" text-anchor="middle" fill="var(--ochre-text)" font-size="10">WAL (/dev/shmem)</text>
    <text x="300" y="218" text-anchor="middle" fill="var(--text-tertiary)" font-size="10">Journal files (.jsonl) + serial console capture</text>
    <rect x="615" y="10" width="175" height="230" rx="4" fill="var(--canvas)" stroke="var(--border)" />
    <text x="629" y="30" fill="var(--text-secondary)" font-size="11" font-weight="600">HOST (macOS)</text>
    <rect x="629" y="54" width="147" height="48" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="702" y="82" text-anchor="middle" fill="var(--text-primary)" font-size="11" font-weight="600">rq_verify.py</text>
    <rect x="629" y="124" width="147" height="48" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="702" y="152" text-anchor="middle" fill="var(--text-primary)" font-size="11" font-weight="600">rq_export.py</text>
    <rect x="805" y="10" width="145" height="230" rx="4" fill="var(--canvas)" stroke="var(--border)" />
    <text x="819" y="30" fill="var(--text-secondary)" font-size="11" font-weight="600">BROWSER</text>
    <rect x="819" y="54" width="117" height="60" rx="3" fill="var(--surface)" stroke="var(--border-strong)" />
    <text x="877" y="82" text-anchor="middle" fill="var(--text-primary)" font-size="11" font-weight="600">RelayQ UI</text>
    <text x="877" y="98" text-anchor="middle" fill="var(--text-tertiary)" font-size="9">Static JSON (no QNX)</text>
  `;
}

function bindGlobalEvents() {
  document.getElementById('brandBtn').onclick = () => switchView('overview');
  document.querySelectorAll('.nav-tab').forEach(tab => { tab.onclick = () => switchView(tab.dataset.view); });
  document.getElementById('ctaExplore').onclick = () => switchView('recorder');
  document.getElementById('ctaHow').onclick = () => switchView('architecture');
  document.getElementById('verdictBadge').onclick = () => switchView('verification');
  document.getElementById('ovWhatMeans').onclick = () => {
    glossaryOpener = document.getElementById('ovWhatMeans');
    document.getElementById('glossaryDrawer').hidden = false;
    document.getElementById('glossarySearch').focus();
  };
  document.getElementById('glossaryBtn').onclick = () => {
    const g = document.getElementById('glossaryDrawer');
    const open = g.hidden;
    g.hidden = !open;
    document.getElementById('glossaryBtn').setAttribute('aria-expanded', String(open));
    if (open) { glossaryOpener = document.getElementById('glossaryBtn'); document.getElementById('glossarySearch').focus(); }
  };
  document.getElementById('closeGlossaryBtn').onclick = () => {
    document.getElementById('glossaryDrawer').hidden = true;
    document.getElementById('glossaryBtn').setAttribute('aria-expanded', 'false');
    if (glossaryOpener) glossaryOpener.focus();
  };
  document.getElementById('glossarySearch').oninput = (e) => renderGlossary(e.target.value.toLowerCase());
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && !document.getElementById('glossaryDrawer').hidden) {
      document.getElementById('closeGlossaryBtn').click();
    }
  });
  document.getElementById('wtPrev').onclick = () => applyWalkthrough(Math.max(0, wtIndex - 1));
  document.getElementById('wtNext').onclick = () => {
    if (wtIndex === walkthrough.length - 1) switchView('verification');
    else applyWalkthrough(wtIndex + 1);
  };
  document.getElementById('clearSelectionBtn').onclick = () => {
    selectedId = null; selectedLeaseId = null;
    renderOverviewContext(document.getElementById('modePill').textContent === 'Synthetic');
    renderTimeline();
    renderJournal();
  };
  document.getElementById('toggleJournalBtn').onclick = () => {
    setJournalExpanded(document.getElementById('journalDrawer').classList.contains('collapsed'));
  };
  document.querySelectorAll('.filter-btn').forEach(btn => {
    btn.onclick = () => {
      document.querySelectorAll('.filter-btn').forEach(b => b.classList.remove('active'));
      btn.classList.add('active');
      originFilter = btn.dataset.origin;
      renderJournal();
    };
  });
  document.querySelectorAll('.rail-btn').forEach(btn => {
    btn.onclick = () => {
      const lane = btn.dataset.lane;
      activeLane = activeLane === lane ? null : lane;
      document.querySelectorAll('.rail-btn').forEach(b => b.classList.toggle('active', b.dataset.lane === activeLane));
      renderTimeline();
      renderJournal();
    };
  });
}

function svgEl(parent, tag, attrs) {
  const el = document.createElementNS('http://www.w3.org/2000/svg', tag);
  Object.entries(attrs).forEach(([k, v]) => el.setAttribute(k, v));
  parent.appendChild(el);
  return el;
}

function escapeHtml(s) {
  return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
}

window.loadDocument = loadDocument;
init();
