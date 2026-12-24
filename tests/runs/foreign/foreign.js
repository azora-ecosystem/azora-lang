// The functions main.az declares, as a WebAssembly host provides them. A
// String is an address: its length in bytes there, then its UTF-8. It is the
// program's again when the function returns, so the text to keep is copied, to
// pages of its own far above what this program allocates.
(memory) => {
  let text = 0
  const keep = (s) => {
    if (!text) text = memory().grow(64) * 65536 + 63 * 65536
    new Uint8Array(memory().buffer).copyWithin(text, s, s + 4 + length(s))
  }
  const view = () => new DataView(memory().buffer)
  const length = (s) => view().getInt32(s, true)
  return {
    ord: (s) => 1000 + view().getUint8(s + 4),
    chr: (n) => 2000 + n,
    toChars: (s) => 3000 + length(s),
    stringLength: (s, unit) => BigInt(4000 + length(s) * unit),
    print: (x) => process.stdout.write(`print ${x.toFixed(2)}\n`),
    toString: (n) => 5000 + n,
    envVar: (name) => 6000 + length(name),
    wave_sin: (x) => 7000 + x,
    tile_floor: (x) => 8000 + x,
    contains: keep,
    kept: () => text,
  }
}
