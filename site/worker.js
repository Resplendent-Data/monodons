// The SQL engine of the playground, in a worker so that a long query never stops the page.
const enc = new TextEncoder()
const dec = new TextDecoder()

let e = null
let conn = 0n
const loadedFiles = new Set()

function allocBytes(u8) {
  const len = u8.length
  const ptr = e.blood_alloc(Math.max(len, 1), 16) >>> 0
  if (!ptr) throw Error(`Wasm allocation failed (${len} bytes)`)
  if (len > 0) new Uint8Array(e.memory.buffer, ptr, len).set(u8)
  return [ptr, len]
}

function freeBytes(ptr, len) {
  e.blood_free(ptr, Math.max(len, 1))
}

function putFile(name, u8) {
  const [np, nl] = allocBytes(enc.encode(name))
  const [dp, dl] = allocBytes(u8)
  const rc = e.monodons_wasm_vfs_put_file(np, nl, dp, dl)
  freeBytes(np, nl)
  freeBytes(dp, dl)
  if (rc !== 0) throw Error(`Failed to mount ${name} in Monodons VFS`)
  loadedFiles.add(name)
}

function getVersion() {
  const ptr = e.blood_alloc(64, 16) >>> 0
  const n = e.monodons_wasm_version(ptr, 64) >>> 0
  const s = dec.decode(new Uint8Array(e.memory.buffer, ptr, Math.min(n, 64)))
  e.blood_free(ptr, 64)
  return s || '0.3.2'
}

async function preloadSamples() {
  const pairs = [
    ['sales.parquet', './data/sales.parquet'],
    ['shops.parquet', './data/shops.parquet'],
  ]
  const fetched = await Promise.all(
    pairs.map(async ([name, url]) => {
      const r = await fetch(url)
      if (!r.ok) throw Error(`Failed to fetch ${url}: HTTP ${r.status}`)
      return [name, new Uint8Array(await r.arrayBuffer())]
    }),
  )
  for (const [name, u8] of fetched) putFile(name, u8)
}

async function boot() {
  const res = await fetch('./monodons.wasm')
  if (!res.ok) throw Error(`Failed to fetch monodons.wasm: HTTP ${res.status}`)
  let instantiated
  if (typeof WebAssembly.instantiateStreaming === 'function') {
    try {
      instantiated = await WebAssembly.instantiateStreaming(res.clone(), {})
    } catch {
      instantiated = await WebAssembly.instantiate(await res.arrayBuffer(), {})
    }
  } else {
    instantiated = await WebAssembly.instantiate(await res.arrayBuffer(), {})
  }
  e = instantiated.instance.exports
  if (typeof e.__wasm_call_ctors === 'function') e.__wasm_call_ctors()
  const seed = BigInt(Date.now()) ^ (BigInt(Math.floor(Math.random() * 0xffffffff)) << 16n)
  e.monodons_wasm_seed(seed, BigInt(Math.round(performance.now() * 1e6)))
  await preloadSamples()
  conn = e.monodons_wasm_open()
  if (!conn) throw Error('Failed to open Monodons in-memory connection')
  postMessage({
    type: 'ready',
    version: getVersion(),
    files: [...loadedFiles].join(', '),
  })
}

function exec(sql) {
  const [sp, sl] = allocBytes(enc.encode(sql))
  const outLen = Number(e.monodons_wasm_exec(conn, sp, sl, 50n, BigInt(Date.now()) * 1000n))
  freeBytes(sp, sl)
  const bp = e.blood_alloc(Math.max(outLen, 1), 16) >>> 0
  const got = e.monodons_wasm_result_copy(conn, bp, Math.max(outLen, 1)) >>> 0
  const payload = dec.decode(new Uint8Array(e.memory.buffer, bp, Math.min(got, outLen)))
  e.blood_free(bp, Math.max(outLen, 1))
  return payload
}

function runSql(id, sql) {
  const t0 = performance.now()
  let payload
  try {
    payload = exec(sql)
  } catch (err) {
    payload = `err\x1fRuntime\x1f${err?.message ?? String(err)}`
  }
  const elapsedUs = Math.max(1, Math.round((performance.now() - t0) * 1000))
  postMessage({ type: 'result', id, status: payload.startsWith('err\x1f') ? 1 : 0, elapsedUs, payload })
}

onmessage = async ev => {
  const msg = ev.data
  if (!msg || !e) return
  if (msg.type === 'exec') {
    runSql(msg.id, msg.sql)
  } else if (msg.type === 'warm') {
    for (let i = 0; i < 3; i++) exec(msg.sql)
  } else if (msg.type === 'putFile') {
    try {
      putFile(msg.name, new Uint8Array(msg.bytes))
      postMessage({
        type: 'files',
        version: getVersion(),
        files: [...loadedFiles].join(', '),
        added: msg.name,
      })
    } catch (err) {
      postMessage({
        type: 'result',
        id: 0,
        status: 1,
        elapsedUs: 0,
        payload: `err\x1fIO\x1f${err?.message ?? String(err)}`,
      })
    }
  }
}

boot().catch(err => {
  postMessage({ type: 'bootError', message: err?.message ?? String(err) })
})
