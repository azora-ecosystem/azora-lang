(memory) => {
  // A String is its length in bytes, then its bytes.
  const length = (s) => new DataView(memory().buffer).getInt32(s, true)
  return {
    byteCount: (s) => length(s) * 10,
    scaled: (n) => n * 3,
  }
}
