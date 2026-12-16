// The functions main.az declares, as a WebAssembly host provides them. A
// String is an address: its length in bytes there, then its UTF-8.
(memory) => {
  let text = 0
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
    contains: (s) => { text = s },
    kept: () => text,
  }
}
