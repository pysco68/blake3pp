// BLAKE3 in JavaScript, written to be watched rather than to be fast.
//
// It follows src/kernel/kernel.cpp of the library statement by statement,
// so every step it emits names a line of that file: g() is the same eight
// assignments in the same order, round_fn() the same eight g() calls over
// columns then diagonals, and compress() the same state initialiser,
// seven rounds and feed-forward xor. The digests it produces are checked
// against the library's own in selfTest() below.
//
// A trace is a flat list of steps. Each step carries the whole 16-word
// state after it ran, so stepping backwards is a lookup rather than a
// replay.

export const BLOCK_LEN = 64
export const CHUNK_LEN = 1024

export const FLAG_CHUNK_START = 1 << 0
export const FLAG_CHUNK_END = 1 << 1
export const FLAG_PARENT = 1 << 2
export const FLAG_ROOT = 1 << 3

export const IV = [
  0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
]

// kernel.cpp derives the schedule from one permutation applied repeatedly;
// the same recurrence, so the tables cannot drift apart.
const MSG_PERM = [2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8]
export const MSG_SCHEDULE = (() => {
  const rounds = [Array.from({ length: 16 }, (_, i) => i)]
  for (let r = 1; r < 7; r++) {
    rounds.push(rounds[r - 1].map((_, i) => rounds[r - 1][MSG_PERM[i]]))
  }
  return rounds
})()

const u32 = (x) => x >>> 0
const add = (a, b) => u32(a + b)
const rotr = (x, n) => u32((x >>> n) | (x << (32 - n)))
export const hex32 = (x) => u32(x).toString(16).padStart(8, '0')

// The four state words g() touches, by round quartet: columns then
// diagonals, exactly the eight calls in round_fn().
export const QUARTETS = [
  [0, 4, 8, 12], [1, 5, 9, 13], [2, 6, 10, 14], [3, 7, 11, 15],
  [0, 5, 10, 15], [1, 6, 11, 12], [2, 7, 8, 13], [3, 4, 9, 14],
]

// One step per statement of g(), named by the line it runs in kernel.cpp.
// `reads` is what the statement consumes and `write` what it assigns, both
// as state indices, which is all the animation needs to draw the arrows.
const G_STEPS = [
  { line: 'g.0', write: 0, reads: [0, 1], msg: 'mx' },
  { line: 'g.1', write: 3, reads: [3, 0], rot: 16 },
  { line: 'g.2', write: 2, reads: [2, 3] },
  { line: 'g.3', write: 1, reads: [1, 2], rot: 12 },
  { line: 'g.4', write: 0, reads: [0, 1], msg: 'my' },
  { line: 'g.5', write: 3, reads: [3, 0], rot: 8 },
  { line: 'g.6', write: 2, reads: [2, 3] },
  { line: 'g.7', write: 1, reads: [1, 2], rot: 7 },
]

function applyG(v, q, mx, my, k) {
  const [a, b, c, d] = q
  switch (k) {
    case 0: v[a] = add(add(v[a], v[b]), mx); break
    case 1: v[d] = rotr(v[d] ^ v[a], 16); break
    case 2: v[c] = add(v[c], v[d]); break
    case 3: v[b] = rotr(v[b] ^ v[c], 12); break
    case 4: v[a] = add(add(v[a], v[b]), my); break
    case 5: v[d] = rotr(v[d] ^ v[a], 8); break
    case 6: v[c] = add(v[c], v[d]); break
    case 7: v[b] = rotr(v[b] ^ v[c], 7); break
  }
}

const load32 = (bytes, at) =>
  u32(bytes[at] | (bytes[at + 1] << 8) | (bytes[at + 2] << 16) | (bytes[at + 3] << 24))

// compress(), with every statement recorded when `steps` is given.
function compress(cv, block, blockLen, counter, flags, steps) {
  // The order is the source's: the sixteen message words are loaded, and
  // only then is the state built, so the grid stays empty while the strip
  // fills.
  const empty = new Array(16).fill(0)
  const m = new Array(16).fill(0)
  for (let i = 0; i < 16; i++) {
    m[i] = load32(block, 4 * i)
    if (steps) {
      steps.push({ kind: 'load', line: 'c.load', word: i, bytes: [4 * i, 4 * i + 4], v: empty, m: m.slice() })
    }
  }

  const v = [
    cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
    IV[0], IV[1], IV[2], IV[3],
    u32(counter % 0x100000000), u32(Math.floor(counter / 0x100000000)),
    u32(blockLen), u32(flags),
  ]

  if (steps) steps.push({ kind: 'init', line: 'c.init', v: v.slice(), m: m.slice() })

  for (let r = 0; r < 7; r++) {
    const s = MSG_SCHEDULE[r]
    for (let gi = 0; gi < 8; gi++) {
      const q = QUARTETS[gi]
      const mx = m[s[2 * gi]]
      const my = m[s[2 * gi + 1]]
      for (let k = 0; k < 8; k++) {
        applyG(v, q, mx, my, k)
        if (steps) {
          const t = G_STEPS[k]
          steps.push({
            kind: 'g',
            line: t.line,
            round: r,
            gi,
            k,
            quartet: q,
            write: q[t.write],
            reads: t.reads.map((i) => q[i]),
            rot: t.rot,
            msgWord: t.msg === 'mx' ? s[2 * gi] : t.msg === 'my' ? s[2 * gi + 1] : undefined,
            v: v.slice(),
            m,
          })
        }
      }
    }
  }

  for (let i = 0; i < 8; i++) {
    v[i] = u32(v[i] ^ v[i + 8])
    v[i + 8] = u32(v[i + 8] ^ cv[i])
    if (steps) {
      steps.push({ kind: 'feed', line: 'c.feed', write: i, reads: [i, i + 8], v: v.slice(), m })
    }
  }
  return v
}

// The recursive definition: a range of at most one chunk is a chunk, and
// anything longer splits at the largest power-of-two chunk boundary below
// its length. Every compression is recorded in the order it runs, and
// every node of the tree records which compression produces its chaining
// value, so the picture can fill in as the walk reaches it.
function hashRange(bytes, start, end, chunkIndex, isRoot, log, nodes) {
  const len = end - start
  if (len <= CHUNK_LEN) {
    let cv = IV.slice()
    const blocks = Math.max(1, Math.ceil(len / BLOCK_LEN))
    const id = `c${chunkIndex}`
    for (let b = 0; b < blocks; b++) {
      const bs = start + b * BLOCK_LEN
      const be = Math.min(bs + BLOCK_LEN, end)
      const block = new Uint8Array(BLOCK_LEN)
      block.set(bytes.subarray(bs, be))
      let flags = 0
      if (b === 0) flags |= FLAG_CHUNK_START
      if (b === blocks - 1) {
        flags |= FLAG_CHUNK_END
        if (isRoot) flags |= FLAG_ROOT
      }
      const blockLen = be - bs
      const out = compress(cv, block, blockLen, chunkIndex, flags)
      log.push({
        kind: 'chunk', chunk: chunkIndex, block: b, blocks,
        cv: cv.slice(), bytes: block, blockLen, counter: chunkIndex, flags,
        out: out.slice(0, 8), node: id, final: b === blocks - 1,
      })
      cv = out.slice(0, 8)
    }
    const node = {
      id, kind: 'chunk', span: [chunkIndex, chunkIndex + 1], children: [],
      level: 0, cv, from: log.length - blocks, at: log.length - 1, blocks,
      full: len === CHUNK_LEN,
    }
    nodes.push(node)
    return node
  }
  let split = CHUNK_LEN
  while (split * 2 < len) split *= 2
  const leftChunks = split / CHUNK_LEN
  const left = hashRange(bytes, start, start + split, chunkIndex, false, log, nodes)
  const right = hashRange(bytes, start + split, end, chunkIndex + leftChunks, false, log, nodes)
  const block = new Uint8Array(BLOCK_LEN)
  for (let i = 0; i < 8; i++) {
    block[4 * i] = left.cv[i] & 0xff
    block[4 * i + 1] = (left.cv[i] >>> 8) & 0xff
    block[4 * i + 2] = (left.cv[i] >>> 16) & 0xff
    block[4 * i + 3] = (left.cv[i] >>> 24) & 0xff
    block[32 + 4 * i] = right.cv[i] & 0xff
    block[32 + 4 * i + 1] = (right.cv[i] >>> 8) & 0xff
    block[32 + 4 * i + 2] = (right.cv[i] >>> 16) & 0xff
    block[32 + 4 * i + 3] = (right.cv[i] >>> 24) & 0xff
  }
  const flags = FLAG_PARENT | (isRoot ? FLAG_ROOT : 0)
  const out = compress(IV, block, BLOCK_LEN, 0, flags)
  const id = `p${nodes.length}`
  log.push({
    kind: 'parent', chunk: chunkIndex, block: 0, blocks: 1,
    cv: IV.slice(), bytes: block, blockLen: BLOCK_LEN, counter: 0, flags,
    out: out.slice(0, 8), left: left.cv.slice(), right: right.cv.slice(),
    node: id, final: true,
  })
  const node = {
    id, kind: 'parent', span: [left.span[0], right.span[1]],
    children: [left.id, right.id],
    level: Math.max(left.level, right.level) + 1,
    cv: out.slice(0, 8), from: log.length - 1, at: log.length - 1, blocks: 1,
  }
  nodes.push(node)
  return node
}

// Everything a view needs about one input: the compressions in order,
// the tree they build, and the digest they end at.
export function plan(bytes) {
  const log = []
  const nodes = []
  const root = hashRange(bytes, 0, bytes.length, 0, true, log, nodes)
  const digest = root.cv.map(hex32).map((h) =>
    h.match(/../g).reverse().join('')).join('')
  return {
    bytes,
    compressions: log,
    nodes,
    root: root.id,
    chunks: Math.max(1, Math.ceil(bytes.length / CHUNK_LEN)),
    digest,
  }
}

// The steps inside one compression, ready to be walked.
export function trace(c) {
  const steps = []
  compress(c.cv, c.bytes, c.blockLen, c.counter, c.flags, steps)
  return steps
}

export const hashHex = (bytes) => plan(bytes).digest

// Checked against the library: blake3ppsum over the same three inputs.
export function selfTest() {
  const enc = new TextEncoder()
  const seq = new Uint8Array(3000)
  for (let i = 0; i < seq.length; i++) seq[i] = i % 251
  const cases = [
    [new Uint8Array(0), 'af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262'],
    [enc.encode('abc'), '6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85'],
    [seq, '5fade288bf27444bee55ba2babb98c3c922c1e84c2e445e7d1f6da24756f5060'],
  ]
  return cases.every(([input, want]) => hashHex(input) === want)
}

// The same compressions, grouped the way a wide kernel runs them: full
// chunks go `lanes` at a time and advance block by block in lockstep,
// which is legal because the step sequence of compress() does not depend
// on its data (Blake3Simd.vue checks that for every batch it shows). A
// chunk that is not full and every parent merge stay on their own, which
// is where the real hash_many hands back to the single-chunk path. The
// parent merges all come after the chunks here; the library's hasher
// merges as it goes, which changes the order but not the result.
export function units(p, lanes) {
  const byNode = new Map()
  p.compressions.forEach((c, at) => {
    if (!byNode.has(c.node)) byNode.set(c.node, [])
    byNode.get(c.node).push(at)
  })
  const chunkNodes = p.nodes.filter((n) => n.kind === 'chunk')
    .sort((a, b) => a.span[0] - b.span[0])
  const out = []

  const emit = (group) => {
    const blocks = Math.max(...group.map((n) => n.blocks))
    for (let b = 0; b < blocks; b++) {
      out.push({
        width: group.length,
        block: b,
        blocks,
        kind: 'chunk',
        entries: group
          .filter((n) => b < n.blocks)
          .map((n) => ({ at: byNode.get(n.id)[b], node: n.id, chunk: n.span[0], block: b })),
      })
    }
  }

  let batch = []
  for (const n of chunkNodes) {
    if (!n.full) {
      if (batch.length) { emit(batch); batch = [] }
      emit([n])
      continue
    }
    batch.push(n)
    if (batch.length === lanes) { emit(batch); batch = [] }
  }
  if (batch.length) emit(batch)

  for (const n of p.nodes) {
    if (n.kind !== 'parent') continue
    out.push({
      width: 1, block: 0, blocks: 1, kind: 'parent',
      entries: [{ at: byNode.get(n.id)[0], node: n.id, chunk: n.span[0], block: 0 }],
    })
  }
  return out
}
