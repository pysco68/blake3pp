<script setup>
// The algorithm, walked: a message goes in, and the view steps through
// the pipeline down to single statements of g(), with the state and the
// message words shown as they change and the source line that is running
// highlighted beside them.
//
// The numbers come from blake3-trace.js, which follows the library's
// scalar kernel statement by statement and is checked against the
// library's own digests on mount. Everything shown is read off one
// position (which compression, which step), so there is no separate
// animation state to keep in sync.
import { ref, shallowRef, computed, onMounted, onBeforeUnmount } from 'vue'
import { plan, trace, hex32, MSG_SCHEDULE, FLAG_CHUNK_START, FLAG_CHUNK_END,
  FLAG_PARENT, FLAG_ROOT, selfTest } from './blake3-trace.js'
import { layout, TW } from './tree-layout.js'
import { G_SRC, ROUND_SRC, COMPRESS_SRC, RATES } from './kernel-source.js'
import './blake3-views.css'

const PRESETS = [
  { label: 'abc', text: 'abc' },
  { label: 'one block', text: 'BLAKE3 compresses 64 bytes at a time, and this is 64 bytes.' },
  { label: 'three chunks', text: null, bytes: 2500 },
]

const input = ref('abc')
const the = shallowRef(null)      // the plan for the current input
const steps = shallowRef([])      // the steps of the current compression
const ci = ref(0)                 // which compression
const i = ref(0)                  // which step
const playing = ref(false)
const rate = ref(8)               // steps per second
const verified = ref(false)
let raf = 0, carry = 0, last = 0

const encode = (text) => new TextEncoder().encode(text)
const hashInput = () => load(encode(input.value))
function usePreset(p) {
  input.value = p.text ?? `${p.bytes} bytes of 0, 1, 2, …`
  load(bytesOf(p))
}

const bytesOf = (p) => {
  if (p.bytes) {
    const b = new Uint8Array(p.bytes)
    for (let k = 0; k < b.length; k++) b[k] = k % 251
    return b
  }
  return new TextEncoder().encode(p.text)
}

function load(bytes) {
  stop()
  the.value = plan(bytes)
  ci.value = 0
  openCompression(0)
}
function openCompression(n) {
  ci.value = n
  steps.value = trace(the.value.compressions[n])
  i.value = 0
}

const cur = computed(() => steps.value[i.value] ?? null)
const comp = computed(() => the.value?.compressions[ci.value] ?? null)
const state = computed(() => cur.value?.v ?? new Array(16).fill(0))
const msg = computed(() => cur.value?.m ?? new Array(16).fill(0))
const quartet = computed(() => (cur.value?.kind === 'g' ? cur.value.quartet : []))
const roleOf = (idx) => {
  const at = quartet.value.indexOf(idx)
  return at < 0 ? '' : ['a', 'b', 'c', 'd'][at]
}
const flagNames = computed(() => {
  const f = comp.value?.flags ?? 0
  return [
    f & FLAG_CHUNK_START ? 'CHUNK_START' : '',
    f & FLAG_CHUNK_END ? 'CHUNK_END' : '',
    f & FLAG_PARENT ? 'PARENT' : '',
    f & FLAG_ROOT ? 'ROOT' : '',
  ].filter(Boolean).join(' | ') || 'none'
})
// Which message words this g() reads, so the strip can point at them.
const liveMsg = computed(() => {
  const s = cur.value
  if (!s || s.kind !== 'g') return []
  const sch = MSG_SCHEDULE[s.round]
  return [sch[2 * s.gi], sch[2 * s.gi + 1]]
})
const phase = computed(() => cur.value?.kind ?? 'load')

// The tree, drawn as it is produced. A node's chaining value exists once
// the compression that writes it has run to its last statement, so the
// picture fills in at the pace of the walk and empties again on restart.
const nodes = computed(() => the.value?.nodes ?? [])
const done = (n) => ci.value > n.at ||
  (ci.value === n.at && i.value >= steps.value.length - 1)
const L = computed(() => layout(nodes.value, the.value?.chunks ?? 1))
const nodeById = (id) => nodes.value.find((n) => n.id === id)
const edges = computed(() => nodes.value.flatMap((n) =>
  n.children.map((c) => ({ from: nodeById(c), to: n, key: `${c}->${n.id}` }))))
// How far through its own work a node is: the compressions it owns, plus
// the fraction of the one running now. A chunk owns one per 64-byte
// block, a parent owns the single merge.
const progressOf = (n) => {
  if (ci.value > n.at) return 1
  if (ci.value < n.from) return 0
  const total = n.at - n.from + 1
  const inner = steps.value.length ? (i.value + 1) / steps.value.length : 0
  return Math.min(1, (ci.value - n.from + inner) / total)
}
// The node's own caption: its chaining value once it has one, otherwise
// where inside it the walk has got to.
const captionOf = (n) => {
  if (done(n)) return shortCv(n)
  if (progressOf(n) === 0) return '·'
  return n.kind === 'chunk'
    ? `block ${comp.value.block + 1}/${n.blocks} · r${(cur.value?.round ?? 0) + 1}`
    : `round ${(cur.value?.round ?? 0) + 1}/7`
}

// Chaining values print in the digest's byte order, so the root's first
// word reads as the first bytes of the hash rather than as its mirror.
const leHex = (w) => hex32(w).match(/../g).reverse().join('')
const shortCv = (n) => (done(n) ? leHex(n.cv[0]) + '…' : '·')

const rootNode = computed(() => nodeById(the.value?.root))
const revealed = computed(() => !!rootNode.value && done(rootNode.value))
const digestShown = computed(() => revealed.value ? the.value.digest : '·'.repeat(64))

// Restarting empties the tree and the digest with it: both are read off
// the position, so there is nothing separate to clear.
function restart() {
  stop()
  openCompression(0)
}

// What the four rows of the state are, which is the clearest place to see
// a chaining value: the first two rows are the one coming in.
const ROW_LABELS = ['cv', 'cv', 'iv', 'ctr/len/flags']
const activeLine = computed(() => cur.value?.line ?? '')
const progress = computed(() =>
  steps.value.length ? (100 * (i.value + 1)) / steps.value.length : 0)

function tick(t) {
  if (!playing.value) return
  if (!last) last = t
  carry += ((t - last) / 1000) * rate.value
  last = t
  while (carry >= 1) {
    carry -= 1
    if (i.value + 1 < steps.value.length) i.value += 1
    else if (ci.value + 1 < the.value.compressions.length) openCompression(ci.value + 1)
    else { stop(); return }
  }
  raf = requestAnimationFrame(tick)
}
function play() {
  if (playing.value) return stop()
  playing.value = true
  last = 0; carry = 0
  raf = requestAnimationFrame(tick)
}
function stop() {
  playing.value = false
  if (raf) cancelAnimationFrame(raf)
  raf = 0
}
const stepBy = (n) => {
  stop()
  i.value = Math.min(steps.value.length - 1, Math.max(0, i.value + n))
}
// To the first statement of the next g(), which is the unit people follow.
function nextG() {
  stop()
  const at = steps.value.findIndex((s, n) => n > i.value && s.kind === 'g' && s.k === 0)
  i.value = at < 0 ? steps.value.length - 1 : at
}

// The prerendered page has only the placeholder; the walk is built in the
// browser.
onMounted(() => {
  verified.value = selfTest()
  load(encode(input.value))
})
onBeforeUnmount(stop)
</script>

<template>
  <div class="b3 b3-scalar">
    <div v-if="!the" class="b3-loading">The walk runs in your browser and needs JavaScript.</div>
    <div v-else class="b3-body">
      <div class="toolbar">
        <input v-model="input" spellcheck="false" aria-label="Message to hash" @keyup.enter="hashInput">
        <button class="go" @click="hashInput">hash it</button>
        <button v-for="p in PRESETS" :key="p.label" class="chip" @click="usePreset(p)">{{ p.label }}</button>
      </div>
      <div class="toolbar">
        <button aria-label="Step back" @click="stepBy(-1)">‹</button>
        <button class="go" @click="play">{{ playing ? 'pause' : 'run' }}</button>
        <button aria-label="Step forward" @click="stepBy(1)">›</button>
        <button @click="nextG">next g()</button>
        <button @click="restart">restart</button>
        <select v-model.number="rate" aria-label="Speed">
          <option v-for="r in RATES" :key="r.value" :value="r.value">{{ r.label }}</option>
        </select>
      </div>

      <div class="panes">
        <div class="left">
          <div class="crumbs">
            <span class="on">{{ the.bytes.length }} B</span>
            <span :class="{ on: comp.kind === 'chunk' }">
              chunk {{ comp.chunk }}<template v-if="the.chunks > 1">/{{ the.chunks }}</template>
            </span>
            <span :class="{ on: comp.kind === 'parent' }">{{ comp.kind === 'parent' ? 'parent' : `block ${comp.block}/${comp.blocks}` }}</span>
            <span :class="{ on: phase === 'g' }">round {{ (cur.round ?? 0) + 1 }}/7</span>
            <span :class="{ on: phase === 'g' }">g {{ (cur.gi ?? 0) + 1 }}/8</span>
            <span class="flags">{{ flagNames }}</span>
          </div>

          <div class="gridwrap">
            <div class="rowlabels">
              <span v-for="(l, r) in ROW_LABELS" :key="r">{{ l }}</span>
            </div>
            <div class="grid">
              <div
                v-for="(w, n) in state"
                :key="n"
                class="cell mono"
                :class="[roleOf(n), { hit: cur && cur.write === n, lit: cur && cur.reads?.includes(n) }]"
              >
                <span class="idx">v{{ n }}</span>
                <span class="val">{{ hex32(w) }}</span>
                <span v-if="roleOf(n)" class="role">{{ roleOf(n) }}</span>
              </div>
            </div>
          </div>

          <div class="mstrip mono">
            <span
              v-for="(w, n) in msg"
              :key="n"
              class="mw"
              :class="{ lit: liveMsg.includes(n), hit: cur && cur.kind === 'load' && cur.word === n }"
            >{{ hex32(w) }}</span>
          </div>

          <svg class="tree" :viewBox="`0 0 ${TW} ${L.height}`" role="img" aria-label="The chaining-value tree, filling in as the walk runs">
            <line
              v-for="e in edges"
              :key="e.key"
              :x1="L.x(e.from)" :y1="L.y(e.from)"
              :x2="L.x(e.to)" :y2="L.y(e.to) + L.nh"
              :class="{ on: done(e.from) }"
            />
            <g
              v-for="n in nodes"
              :key="n.id"
              :class="['node', n.kind, { done: done(n), here: comp.node === n.id }]"
              @click="openCompression(n.at)"
            >
              <rect class="fill" :x="L.x(n) - L.nw / 2" :y="L.y(n)" :width="L.nw * progressOf(n)" :height="L.nh" rx="2" />
              <rect class="edge" :x="L.x(n) - L.nw / 2" :y="L.y(n)" :width="L.nw" :height="L.nh" rx="2" />
              <text v-if="L.labels" :x="L.x(n)" :y="L.y(n) + 9">{{ n.kind === 'chunk' ? `chunk ${n.span[0]}` : `parent ${n.span[0]}–${n.span[1] - 1}` }}</text>
              <text v-if="L.labels" :x="L.x(n)" :y="L.y(n) + 18" class="cv">{{ captionOf(n) }}</text>
            </g>
          </svg>

          <div class="bar"><i :style="{ width: `${progress}%` }" /></div>
        </div>

        <div class="right">
          <div class="frame">compress(cv, block, len, counter, flags)</div>
          <pre class="code"><code
            v-for="(l, n) in COMPRESS_SRC"
            :key="n"
            :class="{ pc: l.id === activeLine || (phase === 'g' && l.id === 'c.rounds') }"
          >{{ l.text }}</code></pre>

          <template v-if="phase === 'g'">
            <div class="frame">round_fn&lt;{{ cur.round }}&gt;(v, m)</div>
            <pre class="code"><code
              v-for="(l, n) in ROUND_SRC"
              :key="n"
              :class="{ pc: l.gi === cur.gi, cmt: l.gi === -1 }"
            >{{ l.text }}</code></pre>

            <div class="frame">g(v, {{ cur.quartet.join(', ') }}, m[{{ liveMsg[0] }}], m[{{ liveMsg[1] }}])</div>
            <pre class="code"><code
              v-for="(l, n) in G_SRC"
              :key="n"
              :class="{ pc: l.id === activeLine }"
            >{{ l.text }}</code></pre>
          </template>
        </div>
      </div>

      <div class="foot">
        <span class="digest" :class="{ pending: !revealed }">{{ digestShown }}</span>
        <span v-if="!verified" class="bad">✗ this page's BLAKE3 does not match the library's test vectors; the numbers shown are wrong</span>
        <span v-else-if="revealed" class="ok">✓ matches the library on its own vectors</span>
        <span v-else class="sub">the digest is the root's chaining value, so it arrives last</span>
        <span class="sub">{{ the.compressions.length }} compressions · {{ steps.length }} steps in this one</span>
      </div>
    </div>
  </div>
</template>

<style scoped>
.gridwrap { display: grid; grid-template-columns: auto minmax(0, 1fr); gap: 0.35rem; }
.rowlabels { display: grid; grid-template-rows: repeat(4, 1fr); gap: 0.3rem; font-size: 0.7em; opacity: 0.55; text-align: right; }
.rowlabels span { display: flex; align-items: center; justify-content: flex-end; }
.grid { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 0.3rem; }
.cell { position: relative; padding: 0.3rem 0.4rem; border: 1px solid var(--b3-line); border-radius: 0.3rem; }
.cell .idx { display: block; font-size: 0.7em; opacity: 0.55; }
.cell .val { font-size: 0.95em; }
.cell .role { position: absolute; top: 0.15rem; right: 0.35rem; font-size: 0.75em; font-weight: 700; }
.cell.a { border-color: var(--b3-a); } .cell.a .role { color: var(--b3-a); }
.cell.b { border-color: var(--b3-b); } .cell.b .role { color: var(--b3-b); }
.cell.c { border-color: var(--b3-c); } .cell.c .role { color: var(--b3-c); }
.cell.d { border-color: var(--b3-d); } .cell.d .role { color: var(--b3-d); }
.cell.lit { background: var(--b3-lit); }
.cell.hit { background: var(--b3-hit); border-color: var(--b3-accent); }

.mstrip { display: grid; grid-template-columns: repeat(8, minmax(0, 1fr)); gap: 0.2rem; font-size: 0.75em; }
.mw { padding: 0.1rem 0.15rem; border-radius: 0.2rem; opacity: 0.45; text-align: center; }
.mw.lit { opacity: 1; background: var(--b3-fill); font-weight: 600; }
.mw.hit { opacity: 1; background: var(--b3-hit); }

@container (max-width: 26rem) {
  .cell .val, .mstrip { font-size: 0.68em; }
  .mstrip { grid-template-columns: repeat(4, minmax(0, 1fr)); }
}
</style>
