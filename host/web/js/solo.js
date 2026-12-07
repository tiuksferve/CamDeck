/* CamDeck: modo solo (gravação em loop no microSD da câmara) e recuperação dos vídeos.
   Usa os utilitários de app.js ($, el, api, toast, fmtBytes, fmtTime, S). */
'use strict';

const SOLO = { state: null, sel: new Set(), open: new Set(), loaded: false };

// KB por quadro, medidos no OV3660 com qualidade 12 (escala aproximada para as outras)
const SOLO_KB = { QVGA: 9, CIF: 13, HVGA: 16, VGA: 26, SVGA: 38, XGA: 52, HD: 62, SXGA: 85, UXGA: 115, FHD: 125, QXGA: 160 };
const SOLO_Q = { 10: 1.2, 12: 1, 16: 0.78, 22: 0.6 };
const USB_BPS = 850e3;

function soloSettings() { return (SOLO.state && SOLO.state.settings) || {}; }

function soloOnState(st) {
  SOLO.state = st;
  renderSolo();
}

async function soloLoad(refresh) {
  try {
    const r = await api('/api/solo' + (refresh ? '?refresh=1' : ''));
    soloOnState(r.state);
    SOLO.loaded = true;
  } catch (x) { if (refresh) toast(x.message, 'err'); }
}

function soloTabOpened() { soloLoad(!SOLO.loaded || !(SOLO.state && SOLO.state.card)); }

// ── configuração ─────────────────────────────────────────────────────────
function buildSoloOptions() {
  const sizes = ((S.camera && S.camera.info && S.camera.info.sizes) || []).filter(s => SOLO_KB[s.name]);
  const sel = $('#solo-size');
  const sig = sizes.map(s => s.name).join(',');
  if (sel.dataset.sig !== sig) {
    sel.replaceChildren(...sizes.map(s => el('option', { value: s.name }, sizeLabel(s))));
    sel.dataset.sig = sig;
  }
  if (!$('#solo-fps').options.length) {
    $('#solo-fps').append(...[2, 4, 5, 6, 8, 10, 12, 15].map(v => el('option', { value: v }, String(v))));
    $('#solo-minutes').append(...[5, 10, 20, 30, 40, 60, 90, 120, 180].map(v => el('option', { value: v },
      v < 60 ? `${v} minutos` : `${v / 60} hora${v > 60 ? 's' : ''}`)));
  }
}

function soloBytesPerMin(cfg) {
  // medido: a sessão mais recente com pelo menos 2 blocos (o último pode estar a meio)
  const card = SOLO.state && SOLO.state.card;
  const ses = card && card.sessions && card.sessions.find(s => s.segments.length >= 2);
  const kb = (SOLO_KB[cfg.size] || 60) * (SOLO_Q[cfg.quality] || 1);
  const est = kb * 1024 * (cfg.fps || 8) * 60 + (cfg.mic ? 16000 * 2 * 60 : 0);
  if (ses) {
    const full = ses.segments.slice(0, -1);
    const meas = full.reduce((a, s) => a + s.bytes, 0) / full.length;
    return { bpm: meas, measured: true, est };
  }
  return { bpm: est, measured: false, est };
}

function renderSoloEstimate() {
  const cfg = soloSettings();
  if (!cfg.size) { $('#solo-estimate').textContent = ''; return; }
  const { bpm } = soloBytesPerMin({ ...cfg });
  const total = bpm * (cfg.minutes || 40);
  const card = SOLO.state.card;
  let txt = `≈ ${fmtBytes(bpm)} por minuto: os últimos ${cfg.minutes} min ocupam ≈ ${fmtBytes(total)}`;
  if (card && card.total && total > card.total * 0.9) txt += ' (mais do que o cartão: guarda o que couber)';
  txt += `. Recuperar tudo demora ≈ ${Math.ceil(total / USB_BPS / 60)} min pela USB.`;
  if (bpm / 60 > 900e3) txt += ' Débito alto para o cartão: podem perder-se quadros.';
  $('#solo-estimate').textContent = txt;
}

function renderSolo() {
  const st = SOLO.state;
  if (!st) return;
  const cfg = st.settings || {};
  const ready = !!(S.camera && S.camera.ready);
  const has = cfg.size != null;           // firmware com modo solo
  $('#solo-off').hidden = ready;
  if (ready && !has) {
    $('#solo-off').hidden = false;
    $('#solo-off').textContent = 'O firmware da câmara ainda não tem o modo solo: grave o novo com firmware/flash.sh.';
  }
  buildSoloOptions();

  const pill = $('#solo-pill');
  const testing = cfg.test_s > 0 && cfg.recording;
  pill.className = 'pill ' + (cfg.recording ? 'rec' : cfg.on ? 'on' : 'off');
  pill.textContent = cfg.recording ? (testing ? `teste ${cfg.test_s} s` : 'a gravar')
    : cfg.on ? 'ligado' : 'desligado';
  for (const [id, key] of [['#solo-size', 'size'], ['#solo-fps', 'fps'], ['#solo-quality', 'quality'], ['#solo-minutes', 'minutes']]) {
    const e = $(id);
    if (document.activeElement !== e && cfg[key] != null) {
      if (![...e.options].some(o => o.value == cfg[key])) e.append(el('option', { value: cfg[key] }, String(cfg[key])));
      e.value = cfg[key];
    }
  }
  $('#solo-on').checked = !!cfg.on;
  $('#solo-mic').checked = !!cfg.mic;
  if (document.activeElement !== $('#solo-gain')) $('#solo-gain').value = cfg.gain || 4;
  $('#solo-gain-v').textContent = `${$('#solo-gain').value}×`;
  for (const e of $$('#tab-solo input, #tab-solo select, #tab-solo button')) {
    if (e.id === 'solo-cancel') continue;
    e.disabled = !ready || !has;
  }
  $('#solo-gain').disabled = !ready || !has || !cfg.mic;
  const ts = $('#solo-test-state');
  ts.textContent = testing ? `a gravar no cartão… (o vídeo ao vivo fica parado)`
    : cfg.err ? `⚠ ${cfg.err}` : cfg.heat ? `câmara ${cfg.heat}` : '';
  $('#solo-test').textContent = testing ? 'Parar teste' : 'Testar 30 s';
  renderSoloEstimate();
  renderSoloCard();
  renderSoloSessions();
  renderSoloJob();

  const badge = $('#badge-solo');
  const n = st.card && st.card.count;
  badge.hidden = !n;
  badge.textContent = n ? `${n}′` : '';
  badge.title = n ? `${n} minutos gravados no cartão` : '';
}

function renderSoloCard() {
  const card = SOLO.state.card;
  const cfg = soloSettings();
  if (!card) {
    kv($('#solo-card'), [['Estado', cfg.sd === false ? (cfg.err || 'sem cartão') : 'a ler…']]);
    $('#solo-card-meter').style.width = '0';
    return;
  }
  if (!card.mounted) {
    kv($('#solo-card'), [['Estado', card.err || 'sem cartão']]);
    $('#solo-card-meter').style.width = '0';
    return;
  }
  kv($('#solo-card'), [
    ['Cartão', card.card],
    ['Capacidade', fmtBytes(card.total)],
    ['Livre', fmtBytes(card.free)],
    ['Gravações do CamDeck', `${card.count} min · ${fmtBytes(card.bytes)}`],
    ...(cfg.sd_spi ? [['Modo', 'SPI: o LED pisca ao escrever até a câmara ficar sem energia']] : []),
  ]);
  $('#solo-card-meter').style.width = `${Math.round(100 * (1 - card.free / card.total))}%`;
}

function renderSoloSessions() {
  const card = SOLO.state.card;
  const box = $('#solo-sessions');
  const sessions = (card && card.sessions) || [];
  const names = new Set(sessions.flatMap(s => s.segments.map(g => g.name)));
  for (const n of [...SOLO.sel]) if (!names.has(n)) SOLO.sel.delete(n);
  $('#solo-empty').hidden = !card || sessions.length > 0;
  $('#solo-count').textContent = card && card.count ? `${sessions.length} sess${sessions.length > 1 ? 'ões' : 'ão'}` : '';
  box.replaceChildren(...sessions.map((s, i) => {
    const segs = s.segments;
    const nSel = segs.filter(g => SOLO.sel.has(g.name)).length;
    const all = el('input', { type: 'checkbox', title: 'Escolher a sessão toda' });
    all.checked = nSel === segs.length;
    all.indeterminate = nSel > 0 && nSel < segs.length;
    all.addEventListener('change', () => {
      for (const g of segs) all.checked ? SOLO.sel.add(g.name) : SOLO.sel.delete(g.name);
      renderSoloSessions();
    });
    const open = SOLO.open.has(s.session) || (i === 0 && !SOLO.open.size);
    const head = el('div', { class: 'solo-ses-head' }, all,
      el('button', { class: 'ghost solo-ses-title', onclick: () => {
        SOLO.open.has(s.session) ? SOLO.open.delete(s.session) : SOLO.open.add(s.session);
        if (i === 0) SOLO.open.add(-1);
        renderSoloSessions();
      } }, `${open ? '▾' : '▸'} Sessão ${s.session}${i === 0 ? ' (a mais recente)' : ''}`),
      el('span', { class: 'muted' }, `${segs.length} min · ${fmtBytes(s.bytes)}`));
    const chips = el('div', { class: 'chips solo-segs' }, ...segs.map(g => el('button', {
      class: 'chip' + (SOLO.sel.has(g.name) ? ' on' : ''),
      title: `${g.name} · ${fmtBytes(g.bytes)}`,
      onclick: e => {
        // Shift: escolhe o intervalo desde o último clicado
        if (e.shiftKey && SOLO.last && SOLO.last.ses === s.session) {
          const a = Math.min(SOLO.last.seg, g.seg), b = Math.max(SOLO.last.seg, g.seg);
          for (const x of segs) if (x.seg >= a && x.seg <= b) SOLO.sel.add(x.name);
        } else if (SOLO.sel.has(g.name)) SOLO.sel.delete(g.name);
        else SOLO.sel.add(g.name);
        SOLO.last = { ses: s.session, seg: g.seg };
        renderSoloSessions();
      },
    }, `${g.seg}′`)));
    chips.hidden = !open;
    return el('div', { class: 'solo-ses' }, head, chips);
  }));
  const selBytes = sessions.flatMap(s => s.segments).filter(g => SOLO.sel.has(g.name)).reduce((a, g) => a + g.bytes, 0);
  $('#solo-sel').textContent = SOLO.sel.size
    ? `${SOLO.sel.size} min escolhidos · ${fmtBytes(selBytes)} · ≈ ${Math.max(1, Math.round(selBytes / USB_BPS / 60))} min a transferir`
    : 'Escolha os minutos a recuperar (Shift: intervalo).';
  const busy = soloBusy();
  $('#solo-recover').disabled = !SOLO.sel.size || busy || !(S.camera && S.camera.ready);
  $('#solo-del').disabled = !SOLO.sel.size || busy || !(S.camera && S.camera.ready);
}

function soloBusy() {
  const j = SOLO.state && SOLO.state.job;
  return !!(j && (j.phase === 'download' || j.phase === 'convert'));
}

function renderSoloJob() {
  const j = SOLO.state.job;
  const box = $('#solo-job');
  if (!j) { box.hidden = true; return; }
  box.hidden = false;
  box.classList.toggle('err', j.phase === 'error');
  let txt, pct;
  if (j.phase === 'download') {
    const dt = (Date.now() / 1000 - j.started), rate = j.done / Math.max(dt, 1);
    const eta = rate > 0 ? (j.total - j.done) / rate : 0;
    pct = j.total ? j.done / j.total : 0;
    txt = `A transferir ${j.file || ''}: ${fmtBytes(j.done)} de ${fmtBytes(j.total)}`
      + (rate > 1000 ? ` · ${Math.round(rate / 1024)} KB/s · faltam ${fmtTime(eta)}` : '');
  } else if (j.phase === 'convert') {
    pct = j.conv || 0;
    txt = `A converter ${j.file} para MP4… ${Math.round(pct * 100)} %`;
  } else if (j.phase === 'done') {
    pct = 1;
    txt = `Pronto: ${(j.outputs || []).join(', ') || 'nada para converter'} na galeria.`;
  } else {
    pct = 0;
    txt = `A recuperação falhou: ${j.error}`;
  }
  $('#solo-job-text').textContent = txt;
  $('#solo-job-bar').style.width = `${Math.round(pct * 100)}%`;
  $('#solo-cancel').hidden = !soloBusy();
}

async function soloSet(body) {
  try {
    const r = await api('/api/solo', { body });
    soloOnState(r.state);
  } catch (x) { toast(x.message, 'err'); renderSolo(); }
}

$('#solo-on').addEventListener('change', e => soloSet({ on: e.target.checked }));
$('#solo-mic').addEventListener('change', e => soloSet({ mic: e.target.checked }));
$('#solo-size').addEventListener('change', e => soloSet({ size: e.target.value }));
for (const k of ['fps', 'quality', 'minutes']) $(`#solo-${k}`).addEventListener('change', e => soloSet({ [k]: +e.target.value }));
$('#solo-gain').addEventListener('input', e => { $('#solo-gain-v').textContent = `${e.target.value}×`; });
$('#solo-gain').addEventListener('change', e => soloSet({ gain: +e.target.value }));

$('#solo-test').addEventListener('click', async () => {
  const cfg = soloSettings();
  const testing = cfg.test_s > 0 && cfg.recording;
  await soloSet({ test: testing ? 0 : 30 });
  if (!testing) toast('A gravar 30 s no cartão…');
  clearTimeout(SOLO.testTimer);
  SOLO.testTimer = setTimeout(() => soloLoad(true), testing ? 1500 : 33000);
});

$('#solo-refresh').addEventListener('click', () => soloLoad(true));

$('#solo-recover').addEventListener('click', async () => {
  try {
    const r = await api('/api/solo/recover', { body: { names: [...SOLO.sel], delete_after: $('#solo-delafter').checked } });
    SOLO.sel.clear();
    soloOnState(r.state);
  } catch (x) { toast(x.message, 'err'); }
});

$('#solo-cancel').addEventListener('click', () => api('/api/solo/cancel', { method: 'POST' }).catch(() => {}));

$('#solo-del').addEventListener('click', async () => {
  if (!confirm(`Apagar ${SOLO.sel.size} minuto(s) do cartão? Não dá para desfazer.`)) return;
  try {
    const r = await api('/api/solo/delete', { body: { names: [...SOLO.sel] } });
    SOLO.sel.clear();
    soloOnState(r.state);
    toast(`${r.result} bloco(s) apagados`, 'ok');
  } catch (x) { toast(x.message, 'err'); }
});

$('#solo-del-all').addEventListener('click', async () => {
  if (!confirm('Apagar TODAS as gravações do cartão? Não dá para desfazer.')) return;
  try {
    const r = await api('/api/solo/delete', { body: { all: true } });
    SOLO.sel.clear();
    soloOnState(r.state);
    toast(`${r.result} bloco(s) apagados`, 'ok');
  } catch (x) { toast(x.message, 'err'); }
});

$('#solo-format').addEventListener('click', async () => {
  if (!confirm('Formatar o cartão microSD? Apaga TUDO o que lá está, incluindo outros ficheiros.')) return;
  try {
    toast('A formatar… pode demorar um minuto');
    const r = await api('/api/solo/format', { method: 'POST' });
    soloOnState(r.state);
    toast('Cartão formatado', 'ok');
  } catch (x) { toast(x.message, 'err'); }
});

// relógio da transferência (a ETA anda mesmo sem eventos novos)
setInterval(() => { if (SOLO.state && soloBusy() && S.tab === 'solo') renderSoloJob(); }, 1000);
