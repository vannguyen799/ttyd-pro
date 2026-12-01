// Integration test for --persist / --session-router.
//
//   node --test tests/persist.test.mjs            (binary: build/ttyd)
//   TTYD_BIN=/path/to/ttyd node --test tests/persist.test.mjs
//
// Needs bash and Node >= 22 (global WebSocket). Starts its own ttyd instances
// on random loopback ports and kills them, and the shells they ran, at the end.

import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, mkdirSync, writeFileSync, chmodSync, rmSync, realpathSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';

const BIN = process.env.TTYD_BIN || fileURLToPath(new URL('../build/ttyd', import.meta.url));
const AUTH = Buffer.from('u:p').toString('base64');
const SHELL = ['bash', '--norc', '--noprofile'];

const servers = [];
const pids = new Set();
const tmpHome = realpathSync(mkdtempSync(join(tmpdir(), 'ttyd-persist-')));

const sleep = ms => new Promise(r => setTimeout(r, ms));

function alive(pid) {
    try {
        process.kill(pid, 0);
        return true;
    } catch {
        return false;
    }
}

async function waitUntil(fn, ms, what) {
    const end = Date.now() + ms;
    while (Date.now() < end) {
        if (await fn()) return;
        await sleep(50);
    }
    throw new Error(`timed out waiting for ${what}`);
}

async function startServer(flags, { env = {}, cmd = SHELL } = {}) {
    // --session-file '': keep login sessions in memory, never touch the
    // state file of a ttyd that may be running on this host.
    const args = ['-p', '0', '-i', 'lo', '-c', 'u:p', '--session-file', '', ...flags, '-W', ...cmd];
    const child = spawn(BIN, args, {
        env: { ...process.env, PS1: '$ ', ...env },
        stdio: ['ignore', 'ignore', 'pipe'],
    });
    servers.push(child);
    let log = '';
    const port = await new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error(`ttyd did not start:\n${log}`)), 10000);
        child.stderr.on('data', d => {
            log += d;
            const m = log.match(/Listening on port: (\d+)/);
            if (m) {
                clearTimeout(timer);
                resolve(Number(m[1]));
            }
        });
        child.on('exit', code => reject(new Error(`ttyd exited with ${code}:\n${log}`)));
    });
    return { child, port, log: () => log };
}

function connect(port, urlArgs = [], { cols = 80, rows = 24 } = {}) {
    const q = urlArgs.map(a => `arg=${encodeURIComponent(a)}`).join('&');
    const ws = new WebSocket(`ws://127.0.0.1:${port}/ws${q ? `?${q}` : ''}`, ['tty']);
    ws.binaryType = 'arraybuffer';
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    const c = {
        ws,
        out: '',
        outputs: [],
        title: null,
        closeCode: null,
        send: text => ws.send(enc.encode(`0${text}`)),
        cmd: (byte, body = '') => ws.send(enc.encode(byte + body)),
        close: () => ws.close(),
        async waitFor(re, ms = 10000) {
            const end = Date.now() + ms;
            for (;;) {
                const m = typeof re === 'string' ? c.out.includes(re) && [re] : c.out.match(re);
                if (m) return m;
                if (Date.now() > end || c.closeCode !== null)
                    throw new Error(`no ${re} in output (closed: ${c.closeCode}):\n${JSON.stringify(c.out.slice(-600))}`);
                await sleep(30);
            }
        },
    };
    c.opened = new Promise((resolve, reject) => {
        ws.onopen = () => {
            ws.send(enc.encode(JSON.stringify({ AuthToken: AUTH, columns: cols, rows })));
            resolve();
        };
        ws.onerror = () => reject(new Error('websocket error'));
    });
    c.closed = new Promise(resolve => {
        ws.onclose = e => {
            c.closeCode = e.code;
            resolve(e.code);
        };
    });
    ws.onmessage = e => {
        const b = new Uint8Array(e.data);
        const type = String.fromCharCode(b[0]);
        if (type === '0') {
            const text = dec.decode(b.subarray(1), { stream: true });
            c.outputs.push(text);
            c.out += text;
        } else if (type === '1') {
            c.title = dec.decode(b.subarray(1));
        }
    };
    return c;
}

// Run `echo PID=$$` and return the shell's pid.
async function shellPid(c, tag) {
    c.send(`echo ${tag}=$$\r`);
    const m = await c.waitFor(new RegExp(`${tag}=(\\d+)\\r?\\n`));
    const pid = Number(m[1]);
    pids.add(pid);
    return pid;
}

async function sessions(port, auth = true) {
    const res = await fetch(`http://127.0.0.1:${port}/sessions`, {
        headers: auth ? { Authorization: `Basic ${AUTH}` } : {},
    });
    return { status: res.status, body: res.status === 200 ? await res.json() : null };
}

after(async () => {
    for (const s of servers) {
        if (s.exitCode === null) s.kill('SIGTERM');
    }
    await sleep(500);
    for (const s of servers) {
        if (s.exitCode === null) s.kill('SIGKILL');
    }
    // Shells must not outlive ttyd.
    await waitUntil(() => [...pids].every(p => !alive(p)), 5000, 'session shells to exit').catch(() => {
        for (const p of pids) if (alive(p)) process.kill(p, 'SIGKILL');
        throw new Error(`session shells survived ttyd: ${[...pids].filter(alive)}`);
    });
    rmSync(tmpHome, { recursive: true, force: true });
});

// ---------------------------------------------------------------------------

let A; // --persist --session-router, defaults
test('start persistent server', async () => {
    A = await startServer(['--persist', '--url-arg', '--session-router']);
});

test('detach keeps the shell; reattach replays output and keeps state', async () => {
    const c1 = connect(A.port, ['name:t1']);
    await c1.opened;
    await c1.waitFor('$ ');
    c1.send('echo hi; export X=1\r');
    await c1.waitFor(/hi\r\n/);
    const pid = await shellPid(c1, 'P1');
    assert.match(c1.title, /^t1 \(/, 'title names the session');
    c1.close();
    await c1.closed;
    await sleep(300);
    assert.ok(alive(pid), 'shell survives the disconnect');

    const c2 = connect(A.port, ['name:t1']);
    await c2.opened;
    await c2.waitFor(/hi\r\n/);
    assert.ok(c2.outputs[0].startsWith('\x1bc'), 'replay starts with a terminal reset');
    c2.send('echo "X is $X"\r');
    await c2.waitFor('X is 1');
    assert.equal(await shellPid(c2, 'P2'), pid, 'same shell');

    const list = (await sessions(A.port)).body;
    const t1 = list.find(s => s.name === 't1');
    assert.equal(t1.pid, pid);
    assert.equal(t1.clients, 1);
    assert.ok(t1.createdAt > 0 && t1.lastActivity >= t1.createdAt);
    c2.close();
    await c2.closed;
});

test('two clients share one session', async () => {
    const a = connect(A.port, ['name:t2']);
    const b = connect(A.port, ['name:t2']);
    await Promise.all([a.opened, b.opened]);
    await a.waitFor('$ ');
    await b.waitFor('$ ');
    a.send('echo shared-$((6*7))\r');
    await a.waitFor('shared-42');
    await b.waitFor('shared-42');
    b.send('echo from-b-$((5*5))\r');
    await a.waitFor('from-b-25');
    assert.equal((await sessions(A.port)).body.find(s => s.name === 't2').clients, 2);
    a.close();
    b.close();
    await Promise.all([a.closed, b.closed]);
});

test('restart kills and recreates the named session', async () => {
    const old = connect(A.port, ['name:t3']);
    await old.opened;
    await old.waitFor('$ ');
    old.send('export Y=7\r');
    const oldPid = await shellPid(old, 'P3');

    const fresh = connect(A.port, ['restart', 'name:t3']);
    await fresh.opened;
    // Asked for 1001. Whether the peer sees it depends on the libwebsockets
    // build — 4.3 drops the close frame and the browser reports 1006, exactly
    // as for upstream's own closes. Either way it is not 1000, so the UI
    // reconnects (to the new session).
    assert.notEqual(await old.closed, 1000, 'clients of the old session are told to reconnect');
    fresh.send('echo "Y=[$Y]"\r');
    await fresh.waitFor('Y=[]');
    const newPid = await shellPid(fresh, 'P4');
    assert.notEqual(newPid, oldPid);
    await waitUntil(() => !alive(oldPid), 7000, 'old shell to die');
    fresh.close();
    await fresh.closed;
});

test('process exit closes its clients and removes the session', async () => {
    const c = connect(A.port, ['name:t4']);
    await c.opened;
    await c.waitFor('$ ');
    c.send('echo bye; exit 3\r');
    // 1011 is requested; see the restart test about the code actually seen.
    // Not asserted: that `bye` arrives. ttyd writes every byte before closing
    // (checked with a raw socket), but without a close frame Node's WebSocket
    // drops messages it had not dispatched yet when the TCP connection ends.
    await c.closed;
    assert.equal((await sessions(A.port)).body.find(s => s.name === 't4'), undefined);
});

test('/sessions needs the credential', async () => {
    assert.equal((await sessions(A.port, false)).status, 401);
});

test('X-Ttyd-No-Session: 1 gets no login session, so it evicts none', async () => {
    const token = (headers = {}) =>
        fetch(`http://127.0.0.1:${A.port}/token`, { headers: { Authorization: `Basic ${AUTH}`, ...headers } });
    const login = await token();
    const cookie = (login.headers.get('set-cookie') || '').split(';')[0];
    assert.match(cookie, /^ttyd_session=[0-9a-f]+$/, 'a plain Basic login gets a session cookie');
    // More than the 32 saved sessions: each would have pushed the oldest out.
    for (let i = 0; i < 40; i++) {
        const res = await token({ 'X-Ttyd-No-Session': '1' });
        assert.equal(res.status, 200);
        assert.equal(res.headers.get('set-cookie'), null, 'no cookie for a request that declines one');
    }
    const again = await fetch(`http://127.0.0.1:${A.port}/token`, { headers: { Cookie: cookie } });
    assert.equal(again.status, 200, 'the browser login is still valid');
    const other = await token({ 'X-Ttyd-No-Session': '0' });
    assert.ok(other.headers.get('set-cookie'), 'any other value still gets a session');
});

// ---------------------------------------------------------------------------

let B; // short idle, small ring, private HOME with a fake codex
test('start small-buffer server', async () => {
    const bin = join(tmpHome, '.local', 'bin');
    mkdirSync(bin, { recursive: true });
    writeFileSync(join(bin, 'codex'), '#!/bin/sh\nfor a in "$@"; do printf "[%s]" "$a"; done; echo " fake-codex"\n');
    chmodSync(join(bin, 'codex'), 0o755);
    B = await startServer(['--persist', '--url-arg', '--session-router', '--persist-idle', '2', '--persist-buffer', '64k'], {
        env: { HOME: tmpHome, PATH: '/usr/bin:/bin' },
    });
});

test('idle session is reaped', async () => {
    const c = connect(B.port, ['name:idle']);
    await c.opened;
    await c.waitFor('$ ');
    const pid = await shellPid(c, 'P5');
    const keep = connect(B.port, ['noreap', 'name:keep']);
    await keep.opened;
    const keepPid = await shellPid(keep, 'P6');
    c.close();
    keep.close();
    await Promise.all([c.closed, keep.closed]);
    await sleep(1000);
    assert.ok(alive(pid), 'still there before the idle time');
    await waitUntil(() => !alive(pid), 6000, 'idle shell to be reaped');
    const names = (await sessions(B.port)).body.map(s => s.name);
    assert.ok(!names.includes('idle'));
    assert.ok(names.includes('keep') && alive(keepPid), 'noreap session survives');
});

test('cwd: is applied, ~ expanded, a missing directory falls back to home', async () => {
    const tmp = connect(B.port, ['cwd:/tmp', 'name:cw1']);
    await tmp.opened;
    tmp.send('echo "D=$(pwd)"\r');
    await tmp.waitFor('D=/tmp\r');

    const home = connect(B.port, ['cwd:~', 'name:cw2']);
    await home.opened;
    home.send('echo "D=$(pwd)"\r');
    await home.waitFor(`D=${tmpHome}\r`);

    const bad = connect(B.port, ['cwd:/nonexistent-ttyd-test', 'name:cw3']);
    await bad.opened;
    await bad.waitFor('is not a directory');
    bad.send('echo "D=$(pwd)"\r');
    await bad.waitFor(`D=${tmpHome}\r`);
    for (const c of [tmp, home, bad]) c.close();
});

test('agent args are split like xargs; the default command follows the agent', async () => {
    const c = connect(B.port, ["codex:--flag 'a b' \"c d\"", 'name:ag']);
    await c.opened;
    await c.waitFor('[--flag][a b][c d] fake-codex');
    await c.waitFor('$ ');
    c.send('echo after-$((3*3))\r');
    await c.waitFor('after-9');
    assert.equal((await sessions(B.port)).body.find(s => s.name === 'ag').command, 'bash');

    const missing = connect(B.port, ['claude', 'name:ag2']);
    await missing.opened;
    await missing.waitFor('claude CLI not found');
    missing.send('echo still-$((2*4))\r');
    await missing.waitFor('still-8');
    c.close();
    missing.close();
});

test('a paused client does not stall the others and resyncs when it resumes', async () => {
    const slow = connect(B.port, ['name:flow']);
    const fast = connect(B.port, ['name:flow']);
    await Promise.all([slow.opened, fast.opened]);
    await slow.waitFor('$ ');
    await fast.waitFor('$ ');
    slow.cmd('2'); // PAUSE
    await sleep(100);
    fast.send('seq 1 100000; echo DONE-$((1+1))\r');
    await fast.waitFor('DONE-2', 30000);
    assert.ok(!slow.out.includes('DONE-2'), 'paused client got nothing new');
    const mark = slow.out.length;
    slow.cmd('3'); // RESUME
    await slow.waitFor('DONE-2', 15000);
    assert.ok(slow.out.slice(mark).includes('\x1bc'), 'overtaken client is reset and replayed');
    slow.close();
    fast.close();
});

test('an arg longer than 255 bytes does not drop the args after it', async () => {
    const c = connect(B.port, [`cwd:/nonexistent-${'x'.repeat(400)}`, 'name:afterlong']);
    await c.opened;
    await c.waitFor('is not a directory');
    assert.ok((await sessions(B.port)).body.some(s => s.name === 'afterlong'), 'the name: after the long arg is read');
    c.close();
});

test('a paused client of a session whose process exits is closed, not left holding it', async () => {
    const paused = connect(B.port, ['name:pdead']);
    const live = connect(B.port, ['name:pdead']);
    await Promise.all([paused.opened, live.opened]);
    await paused.waitFor('$ ');
    await live.waitFor('$ ');
    paused.cmd('2'); // PAUSE
    await sleep(100);
    live.send('exit 0\r');
    await live.closed;
    const code = await Promise.race([paused.closed, sleep(5000).then(() => 'still open')]);
    assert.notEqual(code, 'still open', 'the paused client is closed with the session');
});

test('a cwd: that is not a directory is echoed without its control characters', async () => {
    const c = connect(B.port, ['cwd:/nonexistent-\x1b]0;PWNED\x07-\x1b[2J-\u009b31m', 'name:cwesc']);
    await c.opened;
    await c.waitFor('is not a directory');
    const notice = c.out.slice(c.out.indexOf("cwd '"), c.out.indexOf('is not a directory'));
    assert.ok(!/[\x00-\x08\x0e-\x1f\x7f\u0080-\u009f]/.test(notice), `no control characters: ${JSON.stringify(notice)}`);
    assert.ok(notice.includes("cwd '/nonexistent-?]0;PWNED?-?[2J-?31m'"), JSON.stringify(notice));
    c.close();
});

test('replay of an overflowed ring restores modes and starts on a line', async () => {
    const c = connect(B.port, ['name:modes']);
    await c.opened;
    await c.waitFor('$ ');
    c.send("printf '\\033[?1000h'; seq 1 20000; echo END-$((2+3))\r");
    await c.waitFor('END-5', 20000);

    const d = connect(B.port, ['name:modes']);
    await d.opened;
    await d.waitFor('END-5', 10000);
    const first = d.outputs[0];
    const prefix = first.match(/^\x1bc(?:\x1b\[\?\d+[hl])*/)[0];
    assert.ok(prefix.includes('\x1b[?1000h'), `mouse mode restored, prefix ${JSON.stringify(prefix)}`);
    const lines = first.slice(prefix.length).split('\r\n');
    assert.equal(Number(lines[1]), Number(lines[0]) + 1, `replay starts on a whole line: ${lines.slice(0, 2)}`);
    c.close();
    d.close();
});

// ---------------------------------------------------------------------------

test('without --persist a closed socket still kills the shell', async () => {
    const C = await startServer(['--url-arg']);
    const c = connect(C.port);
    await c.opened;
    await c.waitFor('$ ');
    const pid = await shellPid(c, 'P7');
    c.close();
    await c.closed;
    await waitUntil(() => !alive(pid), 5000, 'shell to be killed');
    assert.equal((await sessions(C.port)).status, 404, 'no /sessions without --persist');
});

test('--session-router requires --persist and --url-arg', async () => {
    const child = spawn(BIN, ['-p', '0', '--session-router', '--url-arg', 'bash'], { stdio: 'ignore' });
    const code = await new Promise(r => child.on('exit', r));
    assert.notEqual(code, 0);
});
