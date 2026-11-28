// Geometry for the chaining-value tree, shared by the walk and the SIMD view.
//
// The box width follows the number of chunks so a wide input still fits
// the view: past a certain narrowness the boxes keep their progress fill
// and drop their text, which is the part that stops being readable first.
export const TW = 640

export function layout(nodes, chunks) {
  const maxLevel = nodes.reduce((m, n) => Math.max(m, n.level), 0)
  const span = Math.max(1, chunks)
  const nw = Math.max(8, Math.min(74, TW / span - 3))
  const labels = nw >= 46
  const nh = labels ? 22 : 11
  const row = nh + (maxLevel > 3 ? 6 : 12)
  return {
    maxLevel, nw, nh, row, labels,
    height: (maxLevel + 1) * row + 6,
    x: (n) => ((n.span[0] + n.span[1]) / 2 / span) * (TW - nw) + nw / 2,
    y: (n) => (maxLevel - n.level) * row + 4,
  }
}
