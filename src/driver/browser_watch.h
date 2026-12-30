// A development server, page and dedicated worker. Node only serves compiler
// output. The browser owns the live WebAssembly instance and every call to it.
#pragma once

namespace azora::WatchHosts {

inline constexpr const char* browser = R"JS(
const fs = require('node:fs')
const http = require('node:http')
const net = require('node:net')
const root = '/' + require('node:crypto').randomBytes(24).toString('hex') + '/'
const dir = process.argv[2]
const args = JSON.stringify(process.argv.slice(3))
const commands = new net.Socket({fd: 3, readable: true, writable: false})
let pending = '', current, origin

// Keep just the base and latest patch. Each patch carries the complete
// dispatch table and the whole immutable data suffix since the base.
function take(name) {
    const file = dir + '/' + name
    const bytes = fs.readFileSync(file)
    fs.unlinkSync(file)
    return bytes
}
commands.setEncoding('utf8')
commands.on('data', chunk => {
    const lines = (pending + chunk).split('\n')
    pending = lines.pop()
    for (const line of lines) {
        const [type, id, slots] = line.split(' ')
        if (type === 'base') {
            const host = take(id + '.js').toString('utf8')
            const worker = host + '\n;(' + workerMain.toString() + ')(' + args + ')'
            current = {epoch: id, revision: id, worker, bytes: take(id + '.wasm')}
        } else if (type === 'patch') {
            current = {...current, revision: id, slots, patch: take(id + '.patch')}
        } else {
            throw new Error('invalid browser watch command')
        }
        if (!server.listening) server.listen(0, '127.0.0.1')
        else console.error('[watch] browser build ready (' + id + ')')
    }
})
commands.on('end', () => process.exit(0))

const server = http.createServer((request, response) => {
    function send(type, body) {
        response.writeHead(200, {
            'Content-Type': type,
            'Cache-Control': 'no-store',
            'Cross-Origin-Opener-Policy': 'same-origin',
            'Cross-Origin-Embedder-Policy': 'require-corp',
            'Cross-Origin-Resource-Policy': 'same-origin',
            'Content-Security-Policy': "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; worker-src 'self'; connect-src 'self'; style-src 'self'; frame-ancestors 'none'; base-uri 'none'",
            'Referrer-Policy': 'no-referrer',
            'X-Content-Type-Options': 'nosniff'
        })
        response.end(body)
    }
    const {epoch, revision, worker, bytes, patch, slots} = current
    if (request.method === 'GET' && request.headers.host === origin) {
        switch (request.url) {
            case root: return send('text/html; charset=utf-8', page)
            case root + 'style.css': return send('text/css', css)
            case root + 'page.js': return send('text/javascript', '(' + pageMain.toString() + ')()')
            case root + 'version': return send('application/json', JSON.stringify({epoch, revision}))
            case root + epoch + '.js': return send('text/javascript', worker)
            case root + epoch + '.wasm': return send('application/wasm', bytes)
            case root + revision + '.patch':
                if (!patch) break
                response.setHeader('Azora-Table-Size', slots)
                return send('application/wasm', patch)
        }
    }
    response.writeHead(404).end()
})
server.on('listening', () => {
    origin = '127.0.0.1:' + server.address().port
    console.error('[watch] browser http://' + origin + root)
})

const page = `<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Azora · WebAssembly</title><link rel="stylesheet" href="style.css">
<header><strong>Azora</strong><span>WebAssembly</span><output>Connecting…</output></header>
<pre aria-label="Program output"></pre><script src="page.js"></script></html>`
const css = `body { margin:0; color:#d5dfeb; background:#10141c; font:15px/1.6 system-ui }
header { display:flex; gap:1em; align-items:center; padding:1em 4%; border-bottom:1px solid #293340; background:#141c28 }
strong { font-size:1.2em } span { color:#95abc4 } output { margin-left:auto; color:#6ee6bd }
pre { margin:0; padding:1.5em 4%; overflow-wrap:anywhere; white-space:pre-wrap; font:15px/1.55 ui-monospace,monospace }
@media(max-width:500px){ span {display:none} }`

function pageMain() {
    const status = document.querySelector('output')
    const log = document.querySelector('pre')
    let active, misses = 0
    function write(text, error = false) {
        const scroll = window.innerHeight + scrollY >= document.body.scrollHeight - 4
        const part = error ? document.createElement('strong') : document.createTextNode('')
        part.textContent = text
        log.append(part)
        while (log.childNodes.length > 2000) log.firstChild.remove()
        if (scroll) window.scrollTo(0, document.body.scrollHeight)
    }
    async function stop() {
        const old = active
        if (!old) return
        Atomics.store(old.signal, 0, -1)
        Atomics.notify(old.signal, 0)
        if (!old.done) await Promise.race([old.exit, new Promise(resolve => setTimeout(resolve, 1000))])
        old.worker.terminate()
        active = undefined
    }
    function start(version) {
        const signal = new Int32Array(new SharedArrayBuffer(4))
        const worker = new Worker(version.epoch + '.js')
        const session = active = {...version, worker, signal}
        session.exit = new Promise(resolve => {session.finish = resolve})
        function finish(message) {
            session.done = true
            session.finish()
            status.textContent = message
        }
        worker.onmessage = ({data}) => {
            if (session !== active) return
            if (data.text !== undefined) write(data.text, data.stderr)
            if (data.status) status.textContent = data.status
            if (data.done) finish(data.done)
        }
        worker.onerror = event => {
            write(event.message + '\n')
            finish('Runtime error')
        }
        status.textContent = 'Starting…'
        Atomics.store(signal, 0, Number(version.revision))
        worker.postMessage({epoch: version.epoch, signal})
    }
    async function update() {
        try {
            const response = await fetch('version', {signal: AbortSignal.timeout(3000)})
            if (!response.ok) throw new Error('session closed')
            const version = await response.json()
            if (misses) status.textContent = active?.done ? 'Finished' : 'Connected'
            misses = 0
            if (!active || active.epoch !== version.epoch || (active.done && active.revision !== version.revision)) {
                if (active) {
                    await stop()
                    write('\n── Restart ──\n')
                }
                start(version)
            } else if (active.revision !== version.revision) {
                active.revision = version.revision
                Atomics.store(active.signal, 0, Number(version.revision))
                Atomics.notify(active.signal, 0)
            }
        } catch (error) {
            if (++misses >= 3) {
                await stop()
                status.textContent = 'Disconnected'
            }
        } finally {
            setTimeout(update, misses ? 1000 : 150)
        }
    }
    if (crossOriginIsolated && typeof SharedArrayBuffer !== 'undefined') update()
    else status.textContent = 'This browser needs cross-origin isolation and SharedArrayBuffer'
}

// A running Wasm main need never return to the event loop. The page signals
// availability through a shared word. Only a new revision needs a synchronous
// request, permitted here in the worker, never on the UI thread.
function workerMain(args) {
    onmessage = ({data: {epoch, signal}}) => {
        let version = Number(epoch), output = '', last = 0
        function flush() {
            if (output) postMessage({text: output})
            output = ''
            last = performance.now()
        }
        function write(text) {
            output += text
            if (output.length > 16384 || performance.now() - last > 32) flush()
        }
        function load(path) {
            const request = new XMLHttpRequest()
            request.open('GET', path, false)
            request.responseType = 'arraybuffer'
            request.send()
            if (request.status !== 200) throw new Error('Build superseded')
            const module = new WebAssembly.Module(request.response)
            const slots = Number(request.getResponseHeader('Azora-Table-Size'))
            if (slots) {
                const table = host.imports.state.__live_table
                if (slots > table.length) table.grow(slots - table.length)
            }
            return new WebAssembly.Instance(module, host.imports)
        }
        function poll() {
            const wanted = Atomics.load(signal, 0)
            if (wanted <= version) return
            flush()
            try {
                load(wanted + '.patch')
                postMessage({status: 'Hot reload · ' + wanted})
            } catch (error) {
                postMessage({status: 'Reload failed', text: error.message + '\n'})
            }
            version = wanted
        }
        const stopping = () => Atomics.load(signal, 0) < 0
        const host = azoraHost(write, {
            writeError(text) { flush(); postMessage({text, stderr: true}) },
            flush(channel) {
                if (channel === 1) flush()
                return +(channel === 1 || channel === 2)
            },
            __azora_watch_stopping() { poll(); return stopping() }
        }, args)
        host.imports.live = {
            poll,
            delay(ms) {
                flush()
                const end = performance.now() + ms
                while (!stopping() && ms > 0) {
                    poll()
                    Atomics.wait(signal, 0, version, ms)
                    ms = end - performance.now()
                }
            }
        }
        try {
            const initial = load(epoch + '.wasm')
            host.attach(initial)
            host.imports.state = initial.exports
            postMessage({status: 'Running · ' + epoch})
            poll()
            initial.exports.__live_init?.()
            initial.exports.main()
            flush()
            postMessage({done: 'Finished'})
        } catch (error) {
            flush()
            postMessage({done: 'Runtime error', text: error.message + '\n'})
        }
    }
}
)JS";

}  // namespace azora::WatchHosts
