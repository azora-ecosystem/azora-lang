const fs = require('fs')
// Use the compiler-generated host in both the language and Engine suites.
// Validation inspects the module without running a platform-specific main.
const validate = process.argv[2] === '--validate'
const [wasm, host, foreign, ...args] = process.argv.slice(validate ? 3 : 2)
let memory = null
// Synchronous writes keep print, byte writes and flush ordered on pipes.
const output = (fd, data) => {
  const bytes = Buffer.from(data)
  let offset = 0
  while (offset < bytes.length) {
    const n = fs.writeSync(fd, bytes, offset, bytes.length - offset)
    if (!n) throw new Error('short stream write')
    offset += n
  }
}
const byte = Buffer.alloc(1)
const provided = {
  heapPages: () => memory.buffer.byteLength / 65536,
  readByte() {
    try { return fs.readSync(0, byte, 0, 1, null) ? byte[0] : -1 } catch { return -2 }
  },
  writeByte(channel, value) {
    if (channel !== 1 && channel !== 2) return 0
    try {
      output(channel, [value])
      return 1
    } catch { return 0 }
  },
  writeError: text => output(2, text),
}
if (foreign) Object.assign(provided, eval(fs.readFileSync(foreign, 'utf8'))(() => memory))
const requested = new Set()
const services = validate ? new Proxy(provided, {
  get(target, name) {
    if (!(name in target)) requested.add(name)
    return target[name]
  }
}) : provided
const created = eval(fs.readFileSync(host, 'utf8'))((text) => output(1, text), services, args)
const bytes = fs.readFileSync(wasm)
if (validate) {
  const compiled = new WebAssembly.Module(bytes)
  const external = WebAssembly.Module.imports(compiled).filter(entry => requested.has(entry.name))
  console.log('Validated module without executing main. Host services requested:', external.map(entry => entry.name).join(', ') || 'none')
  return
}
WebAssembly.instantiate(bytes, created.imports).then(({ instance }) => {
  memory = instance.exports.memory
  created.attach(instance)
  instance.exports.main()
}).catch((error) => { console.error(String(error)); process.exit(1) })
