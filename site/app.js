// Starts the page (`site.wasm`), the SQL worker (`monodons.wasm`), and what only a browser can do.
import { flick, start } from './host.js'
import { EV } from './abi.js'

const PORTAL_LOGO = 1
const PORTAL_SQL_EDITOR = 2
// Marks that `main.blood` puts where a section starts.
const SECTIONS = { bench: 3, play: 4, docs: 5 }
// Marks of a slider under the pointer, and of one in the hand.
const GRAB = 6, HOLD = 7
const HEADER = 64
const ENGINES = { monodons: 'Monodons', duckdb: 'DuckDB', polars: 'Polars', pandas: 'pandas' }
const BENCH_FILES = ['10000000.json', '100000000.json', '1000000000.json']

function median(values) {
  const s = [...values].sort((a, b) => a - b)
  const m = Math.floor(s.length / 2)
  return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2
}

// Why an engine has no place in a query's ranking, or nothing: one failed run is enough.
function missing(report, trials) {
  if (trials.length !== report.runs || !trials.every((t, i) => t.run === i + 1)) return 'No result'
  const bad = trials.find(t => t.status !== 'ok')
  if (!bad) return ''
  // Either its own limit, or the one for the whole process.
  if (bad.status === 'memory') return `Over ${bad.refused ? report.sql_memory_limit.replace('MB', ' MB') : `${report.process_cap_gb} GB`}`
  return bad.status === 'timeout' ? `Over ${report.deadline_seconds} s` : 'Failed'
}

function encodeBenchWire(report) {
  const versions = Object.entries(ENGINES).map(([id, title]) =>
    `${title} ${report.trials.find(t => t.engine === id && t.version)?.version ?? 'unknown'}`)
  const sysLine = [
    String(report.started ?? '').slice(0, 10),
    report.cpu,
    report.platform,
    `${Math.round((report.ram_bytes ?? 0) / 2 ** 30)} GiB`,
    `Python ${report.python}`,
    `PyArrow ${report.pyarrow}`,
    ...versions,
  ].filter(Boolean).join(', ')
  const lines = [[report.rows, report.runs, sysLine].join('\x1f')]

  for (const [name, rawSql] of Object.entries(report.sql)) {
    const sql = rawSql
      .replace('FROM sales', "FROM 'sales.parquet'")
      .replace('JOIN shops', "JOIN 'shops.parquet'")
    const fields = [name, sql]
    for (const id of Object.keys(ENGINES)) {
      const trials = report.trials.filter(t => t.engine === id && t.case === name)
      const why = missing(report, trials)
      fields.push(why)
      for (const [key, scale] of [['wall_ns', 1e6], ['cpu_ns', 1e6], ['peak_rss_bytes', 2 ** 20]]) {
        fields.push(why ? '0' : (median(trials.map(t => t[key])) / scale).toFixed(4))
      }
    }
    lines.push(fields.join('\x1f'))
  }
  return lines.join('\x1e')
}

function positionPortal(el, surf) {
  if (!surf || !surf.visible) {
    el.style.display = 'none'
    return
  }
  const [x, y, w, h] = surf.rect
  const [cx, cy, cw, ch] = surf.clip
  if (cw > 0 && ch > 0) {
    const x0 = Math.max(x, cx), y0 = Math.max(y, cy)
    const x1 = Math.min(x + w, cx + cw), y1 = Math.min(y + h, cy + ch)
    if (x1 <= x0 || y1 <= y0) {
      el.style.display = 'none'
      return
    }
    const top = Math.max(0, cy - y)
    const right = Math.max(0, (x + w) - (cx + cw))
    const bottom = Math.max(0, (y + h) - (cy + ch))
    const left = Math.max(0, cx - x)
    el.style.clipPath = (top || right || bottom || left)
      ? `inset(${top}px ${right}px ${bottom}px ${left}px)`
      : ''
  } else {
    el.style.clipPath = ''
  }
  el.style.display = 'block'
  el.style.transform = `translate3d(${x}px,${y}px,0)`
  el.style.width = `${w}px`
  el.style.height = `${h}px`
}

async function waitForFonts() {
  if (!document.fonts?.ready) return
  await Promise.race([
    document.fonts.ready,
    new Promise(resolve => setTimeout(resolve, 450)),
  ])
}

const say = text => { document.getElementById('status').textContent = text }

async function copyText(text) {
  try {
    await navigator.clipboard.writeText(text)
    return true
  } catch {
    const ta = document.createElement('textarea')
    ta.value = text
    ta.style.position = 'fixed'
    ta.style.opacity = '0'
    document.body.appendChild(ta)
    ta.select()
    const ok = document.execCommand?.('copy')
    ta.remove()
    return !!ok
  }
}

async function boot() {
  await waitForFonts()

  const portalsRoot = document.getElementById('portals')
  const logoEl = document.getElementById('portal-logo')
  const sqlBox = document.getElementById('portal-sql')
  const sqlEl = document.getElementById('sql')
  const sqlInk = document.getElementById('sql-ink')
  // The text box is the browser's own, with clear letters; the coloured ones lie exactly behind it.
  const paint = () => {
    const sql = sqlEl.value
    const runs = uiRef?.ink(sql) ?? []
    sqlInk.replaceChildren(...(runs.length ? runs : [[0, sql]]).map(([ink, text]) => {
      if (!ink) return document.createTextNode(text)
      const el = document.createElement('span')
      el.className = `ink${ink}`
      el.textContent = text
      return el
    // Without a letter after it, an empty last line would take no room.
    }), '\u200b')
  }
  const setSql = text => {
    sqlEl.value = text
    paint()
    sqlBox.scrollTop = 0
  }
  const fileInput = document.getElementById('local-file-input')
  const bootEl = document.getElementById('boot-veil')

  let uiRef = null
  let sendRef = null
  let scrollByRef = null
  let coastRef = null
  const sectionY = {}
  let reqId = 0
  let pendingEngineReady = null
  let pendingBootErr = null

  const worker = new Worker('./worker.js', { type: 'module' })
  worker.onmessage = ev => {
    const msg = ev.data
    if (!msg) return
    if (msg.type === 'ready') {
      if (!uiRef || uiRef.dead) {
        pendingEngineReady = msg
        return
      }
      uiRef.setEngine()
      sendRef?.()
    } else if (msg.type === 'bootError') {
      if (!uiRef || uiRef.dead) {
        pendingBootErr = msg.message
        return
      }
      uiRef.setSqlResult(1, 0, `err\x1fWebAssembly\x1f${msg.message}`)
      sendRef?.()
    } else if (!uiRef || uiRef.dead) {
      return
    } else if (msg.type === 'files') {
      const ext = msg.added.toLowerCase()
      const fn = ext.endsWith('.csv') || ext.endsWith('.tsv')
        ? 'read_csv'
        : ext.endsWith('.json') || ext.endsWith('.ndjson')
          ? 'read_json'
          : 'read_parquet'
      const q = `SELECT * FROM ${fn}('${msg.added.replace(/'/g, "''")}') LIMIT 25`
      setSql(q)
      uiRef.setEditorText(q, true)
      uiRef.triggerRun()
      sendRef?.()
    } else if (msg.type === 'result') {
      uiRef.setSqlResult(msg.status, msg.elapsedUs, msg.payload)
      sendRef?.()
      const part = msg.payload.split('\x1f')
      say(msg.status ? part.slice(1).join(' error: ') : `${part[4]} ${part[4] === '1' ? 'row' : 'rows'} in ${(msg.elapsedUs / 1000).toFixed(2)} ms`)
    }
  }

  sqlEl.addEventListener('input', () => {
    paint()
    if (uiRef && !uiRef.dead) uiRef.setEditorText(sqlEl.value)
  })
  sqlEl.addEventListener('keydown', ev => {
    if ((ev.metaKey || ev.ctrlKey) && ev.key === 'Enter') {
      ev.preventDefault()
      if (uiRef && !uiRef.dead) {
        uiRef.setEditorText(sqlEl.value)
        uiRef.triggerRun()
        sendRef?.()
      }
    } else if (ev.key === 'Tab' && !ev.shiftKey && !ev.metaKey && !ev.ctrlKey) {
      ev.preventDefault()
      // Old, but the only way that undo knows about; it sends `input` too.
      document.execCommand('insertText', false, '  ')
    }
  })

  // The page scrolls by itself, not the browser: give it back what the editor has no use for.
  const takes = dy => dy < 0 ? sqlBox.scrollTop > 0 : sqlBox.scrollTop + sqlBox.clientHeight < sqlBox.scrollHeight - 1
  sqlBox.addEventListener('wheel', ev => { if (!ev.ctrlKey && takes(ev.deltaY)) ev.stopPropagation() })
  let touchY = null, touchMoves = false
  const thumb = flick()
  const clearSqlTouch = () => { touchY = null; touchMoves = false }
  sqlBox.addEventListener('touchstart', ev => {
    clearSqlTouch()
    if (ev.touches.length !== 1) return
    touchY = ev.touches[0].clientY
    thumb.start(touchY, ev.timeStamp)
  }, { passive: true })
  sqlBox.addEventListener('touchmove', ev => {
    if (touchY === null) return
    const y = ev.touches[0].clientY, dy = touchY - y
    touchY = y
    thumb.move(y, ev.timeStamp)
    touchMoves = !takes(dy)
    if (touchMoves) scrollByRef?.(-dy)
  }, { passive: true })
  sqlBox.addEventListener('touchend', ev => {
    if (touchMoves && !ev.touches.length) coastRef?.(thumb.speed(ev.timeStamp))
    clearSqlTouch()
  }, { passive: true })
  sqlBox.addEventListener('touchcancel', clearSqlTouch, { passive: true })

  fileInput.addEventListener('change', async () => {
    const file = fileInput.files?.[0]
    fileInput.value = ''
    if (!file) return
    const buf = await file.arrayBuffer()
    worker.postMessage({ type: 'putFile', name: file.name, bytes: buf }, [buf])
  })

  function drainActions(ui) {
    for (let guard = 0; guard < 16; guard++) {
      const act = ui.pollAction()
      if (!act) break
      const sep = act.indexOf(':')
      const kind = sep >= 0 ? act.slice(0, sep) : act
      const arg = sep >= 0 ? act.slice(sep + 1) : ''
      if (kind === 'copy') {
        copyText(arg)
      } else if (kind === 'sync_editor') {
        if (sqlEl.value !== arg) setSql(arg)
      } else if (kind === 'run_sql') {
        worker.postMessage({ type: 'exec', id: ++reqId, sql: arg })
      } else if (kind === 'warm_sql') {
        worker.postMessage({ type: 'warm', sql: arg })
      } else if (kind === 'pick_file') {
        fileInput.click()
      } else if (kind === 'open') {
        if (arg.startsWith('http://') || arg.startsWith('https://')) {
          window.open(arg, '_blank', 'noopener,noreferrer')
        } else {
          window.open(arg, '_blank', 'noopener')
        }
      } else if (kind === 'download') {
        const a = document.createElement('a')
        a.href = arg
        a.download = arg
        document.body.appendChild(a)
        a.click()
        a.remove()
      } else if (kind === 'scroll_to') {
        // Not before the frame that shows what was asked for.
        requestAnimationFrame(() => glide(arg))
      }
    }
  }

  let gliding = 0
  function glide(section) {
    const y = sectionY[section]
    if (y === undefined || !scrollByRef) return
    const way = HEADER + 24 - y
    cancelAnimationFrame(gliding)
    if (matchMedia('(prefers-reduced-motion: reduce)').matches) return scrollByRef(way)
    const t0 = performance.now()
    let done = 0
    const tick = now => {
      const t = Math.min(Math.max((now - t0) / 420, 0), 1)
      const to = way * (1 - (1 - t) ** 4)
      scrollByRef(to - done)
      done = to
      if (t < 1) gliding = requestAnimationFrame(tick)
    }
    gliding = requestAnimationFrame(tick)
  }

  const pageEl = document.getElementById('surface')
  // A finger on a slider slides it or scrolls the page, whichever way it goes first.
  let holding = false, finger = null
  const clearFinger = () => { finger = null }
  window.addEventListener('touchstart', ev => {
    cancelAnimationFrame(gliding)
    finger = ev.touches.length === 1 ? { x: ev.touches[0].clientX, y: ev.touches[0].clientY, slides: null } : null
  }, { capture: true, passive: true })
  window.addEventListener('touchend', clearFinger, { capture: true, passive: true })
  window.addEventListener('touchcancel', clearFinger, { capture: true, passive: true })
  window.addEventListener('touchmove', ev => {
    if (!finger || !holding) return
    const dx = Math.abs(ev.touches[0].clientX - finger.x), dy = Math.abs(ev.touches[0].clientY - finger.y)
    if (finger.slides === null && Math.max(dx, dy) > 6) {
      finger.slides = dx >= dy
      if (!finger.slides) { sendRef?.(EV.blur); return }
    }
    ev.stopImmediatePropagation()
    if (ev.cancelable) ev.preventDefault()
  }, { capture: true, passive: false })

  function syncPortals(frame) {
    if (!portalsRoot) return
    const bySlot = new Map()
    for (const s of frame.surfaces ?? []) bySlot.set(s.slotId, s)
    const logoSurf = bySlot.get(PORTAL_LOGO)
    const sqlSurf = bySlot.get(PORTAL_SQL_EDITOR)
    holding = bySlot.has(HOLD)
    const hand = holding ? 'grabbing' : bySlot.has(GRAB) ? 'grab' : uiRef?.over() ? 'pointer' : ''
    if (pageEl.style.cursor !== hand) pageEl.style.cursor = hand
    positionPortal(logoEl, logoSurf)
    logoEl.style.opacity = frame.modal ? '.18' : ''
    positionPortal(sqlBox, frame.modal ? null : sqlSurf)
    for (const [name, slot] of Object.entries(SECTIONS)) {
      const at = bySlot.get(slot)
      if (at) sectionY[name] = at.rect[1]
    }
  }

  await start({
    wasmUrl: 'site.wasm',
    captureScroll: true,
    onReady({ ui, send, scrollBy, coast }) {
      uiRef = ui
      sendRef = send
      scrollByRef = scrollBy
      coastRef = coast
      if (bootEl) bootEl.hidden = true
      drainActions(ui)
      // The first example may have come before there was anything to colour it with.
      paint()
      if (pendingEngineReady) {
        ui.setEngine()
        pendingEngineReady = null
        send()
      } else if (pendingBootErr) {
        ui.setSqlResult(1, 0, `err\x1fWebAssembly\x1f${pendingBootErr}`)
        pendingBootErr = null
        send()
      }
      // Fetch measured benchmark trial JSONs and push into site.wasm
      BENCH_FILES.forEach((file, idx) => {
        fetch(file)
          .then(r => { if (!r.ok) throw Error(file); return r.json() })
          .then(rep => {
            if (!uiRef || uiRef.dead) return
            uiRef.loadBench(idx, encodeBenchWire(rep))
            sendRef?.()
          })
          .catch(() => {})
      })
    },
    onFrame(frame, ui) {
      syncPortals(frame)
      drainActions(ui)
    },
  })
}

boot().catch(err => {
  const errEl = document.getElementById('error')
  const bootEl = document.getElementById('boot-veil')
  if (bootEl) bootEl.hidden = true
  if (errEl) {
    errEl.hidden = false
    errEl.textContent = `This page could not start: ${err?.message ?? String(err)}`
  }
})
