(memory) => {
  // A String is its length in bytes, then its bytes.
  const length = (s) => new DataView(memory().buffer).getInt32(s, true)
  return {
    ord: (s) => length(s) * 100,
    print: (n) => n + 7,
    chr: (s) => length(s) * 1000,
  }
}
