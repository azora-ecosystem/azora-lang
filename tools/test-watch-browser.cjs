// Set NODE_PATH for Playwright Core. Use CHROME_BIN for system Chrome or
// AZORA_TEST_BROWSER=firefox|webkit for Playwright-managed browser builds.
const { chromium, firefox, webkit } = require('playwright-core')
const { spawn } = require('node:child_process')
const { once } = require('node:events')
const fs = require('node:fs')
const os = require('node:os')
const path = require('node:path')
const assert = require('node:assert/strict')
const readline = require('node:readline')
const { setTimeout: wait } = require('node:timers/promises')

const source = `import std.io
func points(i: Int): Int = i * 2
react func tick() {
    remember var count = 0
    count++
    println("turn $count \${points(count)}")
}
react func main(...args: String) {
    println(args[0])
    defer { println("closed") }
    loop {
        tick()
        delay 30
    }
}
`

async function test() {
    const name = process.env.AZORA_TEST_BROWSER || 'chromium'
    const engine = {chromium, firefox, webkit}[name]
    assert.ok(engine?.launch, 'Unknown browser ' + name)
    const browser = await engine.launch(engine === chromium ? {executablePath: process.env.CHROME_BIN} : {})
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'azora-browser-'))
    const save = text => fs.writeFileSync(path.join(dir, 'main.az'), text)
    save(source)
    const cli = spawn(process.env.AZORA_BIN || path.resolve(__dirname, '../build/release/azora'),
        ['run', '--watch', '--wasm', '--browser', 'main.az', '--', '<boot>'], {cwd: dir})
    let events = ''
    readline.createInterface({input: cli.stderr}).on('line', line => {events += line + '\n'})
    async function until(pattern) {
        for (let n = 0; n < 300 && cli.exitCode === null; ++n) {
            const match = events.match(pattern)
            if (match) return match[0]
            await wait(100)
        }
        throw new Error(events || 'watcher did not start')
    }
    const page = await browser.newPage()
    page.on('pageerror', console.error)
    async function output(tab, pattern) {
        await tab.waitForFunction(p => new RegExp(p).test(document.querySelector('pre').textContent), pattern)
        return tab.locator('pre').textContent()
    }
    try {
        const url = await until(/http:\/\/127\.0\.0\.1:\d+\/\w+\//)
        assert.equal((await fetch(new URL('/main.az', url))).status, 404)
        await page.goto(url)
        const first = await output(page, 'turn 4 8')
        assert.match(first, /^<boot>/)
        const worker = page.workers()[0]
        const changed = source.replace('* 2', '* 7').replace('turn ', 'next ')
        save(changed)
        const next = await output(page, 'next ')
        const [, i, value] = next.match(/next (\d+) (\d+)/)
        assert.ok(+i > 4)
        assert.equal(+value, i * 7)
        assert.equal(page.workers()[0], worker)
        save('func broken( {')
        await until(/compilation failed, keeping/)
        const last = (await page.locator('pre').textContent()).length
        await page.waitForFunction(n => document.querySelector('pre').textContent.length > n, last)
        save(changed.replace('* 7', '* 11').replace('next ', 'last '))
        await output(page, 'last ')
        const other = await browser.newPage()
        await other.goto(url)
        await output(other, 'last 1 11')
        await other.close()
        save(source.replace('remember', 'retain'))
        await output(page, 'closed[\\s\\S]*Restart[\\s\\S]*turn 1 2')
        assert.notEqual(page.workers()[0], worker)
        console.log(name, 'watch passed: live WebAssembly, continuity, invalid edit, late join and clean restart')
    } catch (error) {
        console.error(events, await page.locator('body').innerText({timeout:1000}).catch(() => ''))
        throw error
    } finally {
        if (cli.exitCode === null) {
            const exited = once(cli, 'exit')
            cli.kill()
            await exited
        }
        await browser.close()
        fs.rmSync(dir, {recursive:true, force:true})
    }
}
test().catch(error => {console.error(error); process.exitCode = 1})
