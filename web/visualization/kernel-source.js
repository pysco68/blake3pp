// The lines of blake3pp's scalar kernel (src/kernel/kernel.cpp) the walk
// and the SIMD view display. Line ids match the steps blake3-trace.js
// emits. Copied by hand: the trace's self-test checks the digests, not
// this text, so a change to kernel.cpp has to be carried over here.

export const G_SRC = [
  { id: 'g.0', text: 'v[a] = v[a] + v[b] + mx;' },
  { id: 'g.1', text: 'v[d] = xor_rot<16>(v[d], v[a]);' },
  { id: 'g.2', text: 'v[c] = v[c] + v[d];' },
  { id: 'g.3', text: 'v[b] = xor_rot<12>(v[b], v[c]);' },
  { id: 'g.4', text: 'v[a] = v[a] + v[b] + my;' },
  { id: 'g.5', text: 'v[d] = xor_rot<8>(v[d], v[a]);' },
  { id: 'g.6', text: 'v[c] = v[c] + v[d];' },
  { id: 'g.7', text: 'v[b] = xor_rot<7>(v[b], v[c]);' },
]

export const ROUND_SRC = [
  { text: '// Columns.', gi: -1 },
  { text: 'g(v, 0, 4,  8, 12, m[s[0]],  m[s[1]]);', gi: 0 },
  { text: 'g(v, 1, 5,  9, 13, m[s[2]],  m[s[3]]);', gi: 1 },
  { text: 'g(v, 2, 6, 10, 14, m[s[4]],  m[s[5]]);', gi: 2 },
  { text: 'g(v, 3, 7, 11, 15, m[s[6]],  m[s[7]]);', gi: 3 },
  { text: '// Diagonals.', gi: -1 },
  { text: 'g(v, 0, 5, 10, 15, m[s[8]],  m[s[9]]);', gi: 4 },
  { text: 'g(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);', gi: 5 },
  { text: 'g(v, 2, 7,  8, 13, m[s[12]], m[s[13]]);', gi: 6 },
  { text: 'g(v, 3, 4,  9, 14, m[s[14]], m[s[15]]);', gi: 7 },
]

export const COMPRESS_SRC = [
  { id: 'c.load', text: 'for (i = 0; i < 16; ++i) m[i] = load32(src + 4 * i);' },
  { id: 'c.init', text: 'std::array<std::uint32_t, 16> v = {' },
  { id: 'c.init', text: '    cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],' },
  { id: 'c.init', text: '    iv[0], iv[1], iv[2], iv[3],' },
  { id: 'c.init', text: '    counter_lo(counter), counter_hi(counter), len, flags,' },
  { id: 'c.init', text: '};' },
  { id: 'c.rounds', text: 'all_rounds(v.data(), m);' },
  { id: 'c.feed', text: 'for (i = 0; i < 8; ++i) { v[i] ^= v[i + 8]; v[i + 8] ^= cv[i]; }' },
]

// Playback speeds in steps per second, shared by both views.
export const RATES = [
  { value: 2, label: 'slow' },
  { value: 8, label: '1×' },
  { value: 40, label: 'fast' },
  { value: 2000, label: 'flat out' },
]
