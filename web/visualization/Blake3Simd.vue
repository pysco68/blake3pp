<script setup>
// The same walk, one lane per chunk.
//
// A wide kernel runs `lanes` full chunks through compress() together,
// block by block. It is allowed to because the sequence of statements
// does not depend on the data: at every one of the 473 steps each lane
// runs the same line and writes the same state word, and only the values
// differ. That is what this view shows, so the lanes are drawn as rows
// and the state words as columns, and the highlight is a column, one
// instruction crossing every lane at once. The claim is checked on the
// traces shown (checkLockstep), not only stated.
import { ref, shallowRef, computed, onMounted, onBeforeUnmount } from 'vue'
import { plan, units, trace, hex32, MSG_SCHEDULE, selfTest } from './blake3-trace.js'
import { layout, TW } from './tree-layout.js'
import { G_SRC, ROUND_SRC, RATES } from './kernel-source.js'
import './blake3-views.css'

const LANES = [4, 8, 16]
const lanes = ref(4)
const the = shallowRef(null)
const unitList = shallowRef([])
const laneTraces = shallowRef([])   // one step array per lane
const ui = ref(0)
const i = ref(0)
const playing = ref(false)
const rate = ref(40)
const verified = ref(false)
const lockstep = ref(false)
let raf = 0, carry = 0, last = 0

const sample = (chunks) => {
  const b = new Uint8Array(chunks * 1024)
  for (let k = 0; k < b.length; k++) b[k] = (k * 7) % 251
  return b
}

function load(n = lanes.value) {
  stop()
  lanes.value = n
  the.value = plan(sample(n * 2))   // twice the lanes, so a second batch follows
  unitList.value = units(the.value, n)
  openUnit(0)
}
function openUnit(n) {
  ui.value = n
  const u = unitList.value[n]
  laneTraces.value = u.entries.map((e) => trace(the.value.compressions[e.at]))
  i.value = 0
  lockstep.value = checkLockstep()
}
// The claim the view makes, checked rather than asserted: every lane of
// this unit runs the same line and writes the same word at every step.
function checkLockstep() {
  const t = laneTraces.value
  if (t.length < 2) return true
  return t.every((lane) => lane.length === t[0].length &&
    lane.every((s, k) => s.line === t[0][k].line && s.write === t[0][k].write))
}

const unit = computed(() => unitList.value[ui.value] ?? null)
const steps = computed(() => laneTraces.value[0] ?? [])
const cur = computed(() => steps.value[i.value] ?? null)
const laneRows = computed(() =>
  laneTraces.value.map((lane, n) => ({
    chunk: unit.value.entries[n].chunk,
    v: lane[i.value]?.v ?? [],
  })))
const written = computed(() => cur.value?.write ?? -1)
const read = computed(() => cur.value?.reads ?? [])
const quartet = computed(() => (cur.value?.kind === 'g' ? cur.value.quartet : []))
const roleOf = (idx) => {
  const at = quartet.value.indexOf(idx)
  return at < 0 ? '' : ['a', 'b', 'c', 'd'][at]
}
const liveMsg = computed(() => {
  const s = cur.value
  if (!s || s.kind !== 'g') return []
  const sch = MSG_SCHEDULE[s.round]
  return [sch[2 * s.gi], sch[2 * s.gi + 1]]
})
const phase = computed(() => cur.value?.kind ?? 'load')
const activeLine = computed(() => cur.value?.line ?? '')

// Per node: how much of its own work is behind the walk. A chunk owns one
// compression per block and a parent owns its single merge, so the same
// count over `blocks` covers both.
const nodes = computed(() => the.value?.nodes ?? [])
const L = computed(() => layout(nodes.value, the.value?.chunks ?? 1))
const edges = computed(() => nodes.value.flatMap((n) =>
  n.children.map((c) => ({
    from: nodes.value.find((x) => x.id === c), to: n, key: `${c}->${n.id}`,
  }))))
const progressByNode = computed(() => {
  const acc = {}
  for (const n of nodes.value) acc[n.id] = 0
  unitList.value.forEach((u, k) => {
    if (k > ui.value) return
    const inner = k === ui.value
      ? (steps.value.length ? (i.value + 1) / steps.value.length : 0)
      : 1
    for (const e of u.entries) acc[e.node] += inner
  })
  for (const n of nodes.value) acc[n.id] = Math.min(1, acc[n.id] / n.blocks)
  return acc
})
const progressOf = (n) => progressByNode.value[n.id] ?? 0
const doneNode = (n) => progressOf(n) >= 1
const inBatch = (id) => !!unit.value?.entries.some((e) => e.node === id)
const leHex = (w) => hex32(w).match(/../g).reverse().join('')
const captionOf = (n) => (doneNode(n) ? leHex(n.cv[0]) + '…'
  : progressOf(n) === 0 ? '·'
  : n.kind === 'chunk' ? `${Math.round(progressOf(n) * n.blocks)}/${n.blocks}`
  : `round ${(cur.value?.round ?? 0) + 1}/7`)
const rootDone = computed(() => ui.value >= unitList.value.length - 1 &&
  i.value >= steps.value.length - 1)
const digestShown = computed(() =>
  rootDone.value ? the.value.digest : '·'.repeat(64))

function tick(t) {
  if (!playing.value) return
  if (!last) last = t
  carry += ((t - last) / 1000) * rate.value
  last = t
  while (carry >= 1) {
    carry -= 1
    if (i.value + 1 < steps.value.length) i.value += 1
    else if (ui.value + 1 < unitList.value.length) openUnit(ui.value + 1)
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
function nextG() {
  stop()
  const at = steps.value.findIndex((s, n) => n > i.value && s.kind === 'g' && s.k === 0)
  i.value = at < 0 ? steps.value.length - 1 : at
}
const restart = () => { stop(); openUnit(0) }
// Clicking a node moves the walk to the first unit that works on it.
function jumpTo(n) {
  const at = unitList.value.findIndex((u) => u.entries.some((e) => e.node === n.id))
  if (at >= 0) { stop(); openUnit(at) }
}

onMounted(() => {
  verified.value = selfTest()
  load(4)
})
onBeforeUnmount(stop)
</script>

<template>
  <div class="b3 b3-simd">
    <div v-if="!(the && unit)" class="b3-loading">The lanes run in your browser and need JavaScript.</div>
    <div v-else class="b3-body">
      <div class="toolbar">
        <span class="lab">lanes</span>
        <button
          v-for="n in LANES"
          :key="n"
          class="chip"
          :class="{ on: lanes === n }"
          @click="load(n)"
        >{{ n }}</button>
        <span class="sub">{{ lanes * 2 }} chunks, {{ lanes }} at a time</span>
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
            <span class="on">{{ unit.kind === 'parent' ? 'parent merge' : `block ${unit.block + 1}/${unit.blocks}` }}</span>
            <span :class="{ on: unit.width > 1 }">{{ unit.width }} {{ unit.width > 1 ? 'lanes' : 'lane' }} in flight</span>
            <span :class="{ on: phase === 'g' }">round {{ (cur.round ?? 0) + 1 }}/7</span>
            <span :class="{ on: phase === 'g' }">g {{ (cur.gi ?? 0) + 1 }}/8</span>
            <span v-if="lockstep" class="ok">✓ every lane on the same line, same word</span>
            <span v-else class="bad">✗ the lanes diverged</span>
          </div>

          <svg class="tree" :viewBox="`0 0 ${TW} ${L.height}`" role="img" aria-label="The chaining-value tree, with the chunks in flight outlined">
            <line
              v-for="e in edges"
              :key="e.key"
              :x1="L.x(e.from)" :y1="L.y(e.from)"
              :x2="L.x(e.to)" :y2="L.y(e.to) + L.nh"
              :class="{ on: doneNode(e.from) }"
            />
            <g
              v-for="n in nodes"
              :key="n.id"
              :class="['node', n.kind, { done: doneNode(n), here: inBatch(n.id) }]"
              @click="jumpTo(n)"
            >
              <rect class="fill" :x="L.x(n) - L.nw / 2" :y="L.y(n)" :width="L.nw * progressOf(n)" :height="L.nh" rx="2" />
              <rect class="edge" :x="L.x(n) - L.nw / 2" :y="L.y(n)" :width="L.nw" :height="L.nh" rx="2" />
              <text v-if="L.labels" :x="L.x(n)" :y="L.y(n) + 9">{{ n.kind === 'chunk' ? `chunk ${n.span[0]}` : `parent ${n.span[0]}–${n.span[1] - 1}` }}</text>
              <text v-if="L.labels" :x="L.x(n)" :y="L.y(n) + 18" class="cv">{{ captionOf(n) }}</text>
            </g>
          </svg>

          <!-- Sixteen state words per lane do not fit a text column; the grid
               scrolls sideways instead of shrinking the numbers. -->
          <div class="lanescroll">
            <div class="lanegrid mono">
              <div class="hrow">
                <span class="lane">lane</span>
                <span
                  v-for="w in 16"
                  :key="w"
                  class="col"
                  :class="{ hit: written === w - 1, lit: read.includes(w - 1), [roleOf(w - 1)]: !!roleOf(w - 1) }"
                >v{{ w - 1 }}<i v-if="roleOf(w - 1)">{{ roleOf(w - 1) }}</i></span>
              </div>
              <div v-for="(r, n) in laneRows" :key="n" class="lrow">
                <span class="lane">chunk {{ r.chunk }}</span>
                <span
                  v-for="(w, k) in r.v"
                  :key="k"
                  class="col"
                  :class="{ hit: written === k, lit: read.includes(k) }"
                >{{ hex32(w) }}</span>
              </div>
              <div class="mrow">
                <span class="lane">m[i]</span>
                <span
                  v-for="w in 16"
                  :key="w"
                  class="col"
                  :class="{ lit: liveMsg.includes(w - 1) }"
                >{{ w - 1 }}</span>
              </div>
            </div>
          </div>
          <span class="sub">every lane reads the same message index out of its own chunk</span>
        </div>

        <div class="right">
          <div class="frame">template &lt;class W&gt; // W = std::simd&lt;std::uint32_t, {{ lanes }}&gt;</div>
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
          <div v-else class="frame dim">loading the block into m[16] and building the state</div>
        </div>
      </div>

      <div class="foot">
        <span class="digest" :class="{ pending: !rootDone }">{{ digestShown }}</span>
        <span v-if="!verified" class="bad">✗ this page's BLAKE3 does not match the library's test vectors; the numbers shown are wrong</span>
        <span v-else-if="rootDone" class="ok">✓ matches the library on its own vectors</span>
        <span class="sub">{{ unitList.length }} units · {{ steps.length }} steps each</span>
      </div>
    </div>
  </div>
</template>

<style scoped>
.lanescroll { overflow-x: auto; }
.lanegrid { display: flex; flex-direction: column; gap: 1px; min-width: 56rem; font-size: 0.72em; }
.hrow, .lrow, .mrow { display: grid; grid-template-columns: 4.2rem repeat(16, minmax(0, 1fr)); gap: 1px; align-items: center; }
.hrow { opacity: 0.6; }
.lane { opacity: 0.65; text-align: right; padding-right: 0.35rem; white-space: nowrap; }
.col { text-align: center; padding: 0.12rem 0; border-radius: 0.15rem; }
.col.lit { background: var(--b3-lit); }
.col.hit { background: var(--b3-hit); font-weight: 700; }
.hrow .col.a { color: var(--b3-a); } .hrow .col.b { color: var(--b3-b); }
.hrow .col.c { color: var(--b3-c); } .hrow .col.d { color: var(--b3-d); }
.hrow .col i { font-style: normal; font-weight: 700; margin-left: 0.15em; }
.mrow { opacity: 0.65; }
.mrow .col.lit { background: var(--b3-fill); opacity: 1; font-weight: 700; }
</style>
