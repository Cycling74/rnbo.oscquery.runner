// Run on an isolated host with ports 1234 and 5678 free. Requires Node 22.13+.
import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { createSocket } from 'node:dgram'
import { once } from 'node:events'
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { DatabaseSync } from 'node:sqlite'
import { setTimeout as sleep } from 'node:timers/promises'

const runner = resolve(process.argv[2])
const home = mkdtempSync(join(tmpdir(), 'rnbo-listeners-'))
const config = join(home, 'runner.json')
const database = join(home, 'Documents/rnbo/oscqueryrunner.sqlite')
mkdirSync(join(home, 'Documents/rnbo'), { recursive: true })
mkdirSync(join(home, '.config/rnbo'), { recursive: true })
writeFileSync(config, '{}')
const udp = createSocket('udp4')
udp.bind(0, '127.0.0.1')
await once(udp, 'listening')
const destination = { ip: '127.0.0.1', port: udp.address().port }
const packets = []
udp.on('message', b => packets.push(b.subarray(0,b.indexOf(0)).toString()))
let server, ws, seq = 0

function sql(statement) {
    const db = new DatabaseSync(database)
    try { db.exec(statement) } finally { db.close() }
}

async function start() {
    server = spawn(runner, ['-d', '-c', config], {
        env: { ...process.env, HOME: home }, stdio: 'inherit'
    })
    for (let i = 0; i < 80; i++) {
        await sleep(50)
        assert.equal(server.exitCode, null)
        ws = new WebSocket('ws://127.0.0.1:5678')
        ws.binaryType = 'arraybuffer'
        const ready = await new Promise(resolve => {
            ws.onopen = () => resolve(true)
            ws.onerror = () => resolve(false)
            setTimeout(() => resolve(false), 500).unref()
        })
        if (ready) return
        ws.close()
    }
    throw Error('runner startup timeout')
}

async function stop() {
    ws?.close()
    if (server && server.exitCode === null && !server.signalCode) {
        const stopped = once(server, 'exit')
        server.kill('SIGINT')
        const timeout = setTimeout(() => server.kill('SIGTERM'), 2000)
        await stopped
        clearTimeout(timeout)
    }
}

function oscString(text) {
    const bytes = Buffer.from(text)
    return Buffer.concat([bytes, Buffer.alloc(4 - bytes.length % 4)])
}

async function command(method, extra = {}, fail = false) {
    const id = String(++seq)
    const data = JSON.stringify({ id, method, params: { ...destination, ...extra } })
    const response = new Promise((resolve, reject) => {
        const timeout = setTimeout(() => reject(Error('no reply for ' + data)), 3000)
        ws.onmessage = ({ data }) => {
            if (typeof data === 'string') return
            const b = Buffer.from(data)
            if (b.toString('ascii', 0, 10) !== '/rnbo/resp') return
            const message = JSON.parse(b.toString('utf8', 16, b.indexOf(0, 16)))
            if (message.id !== id || message.result?.progress === 1) return
            clearTimeout(timeout)
            resolve(message)
        }
    })
    ws.send(Buffer.concat(['/rnbo/cmd', ',s', data].map(oscString)))
    const reply = await response
    assert.equal(!!reply.error, fail, JSON.stringify(reply))
    return reply.result
}

try {
    await start()
    await command('listener_add')
    await stop()
    // Recreate the v24 table with an existing listener.
    sql('ALTER TABLE listeners DROP COLUMN filters; DELETE FROM migrations WHERE id=25')
    await start()
    assert.deepEqual((await command('listener_info')).filters, {})
    const filter = { include: ['/rnbo/listeners/**'], exclude: ['/rnbo/resp'] }
    packets.length = 0
    await command('listener_add', filter)
    await command('listener_add', {ip:'localhost'})
    assert.deepEqual((await command('listener_info')).filters, filter)
    await sleep(50)
    assert.ok(packets.includes('/rnbo/listeners/entries'))
    packets.length = 0
    for (const invalid of [{port:-1},{port:0},{port:65537},{port:1.5},{port:1234},
        {ip:'invalid'}, {include:['/x*']}, {exclude:null}])
        await command('listener_add', invalid, true)
    sql("CREATE TRIGGER deny BEFORE INSERT ON listeners BEGIN SELECT RAISE(ABORT,'injected'); END")
    await command('listener_add', {include:[]}, true)
    await command('listener_add', {port: 12345}, true)
    sql('DROP TRIGGER deny')
    assert.deepEqual((await command('listener_info')).filters, filter)
    await sleep(50)
    assert.deepEqual(packets, [])
    await command('listener_add', {include:[]})
    await stop()
    await start()
    assert.deepEqual((await command('listener_info')).filters, {include:[]})
    await command('listener_add', {exclude:[]})
    await sleep(50)
    assert.ok(packets.includes('/rnbo/resp'))
    await stop()
    sql("UPDATE listeners SET filters='broken'")
    packets.length = 0
    await start()
    assert.equal((await command('listener_info')).active, false)
    await command('listener_add', {}, true)
    assert.deepEqual(packets, [])
    await command('listener_add', filter)
    assert.equal((await command('listener_info')).active, true)
    await command('listener_del')
    await command('listener_info', {}, true)
    await command('listener_add')
    await command('listener_clear', {ip:"0", port:0})
    await command('listener_info', {}, true)
    console.log('Listener command and restart tests passed')
} finally {
    await stop()
    udp.close()
    rmSync(home, {recursive:true})
}
