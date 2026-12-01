# ttyd-pro — a mobile-first fork of ttyd

**ttyd-pro** is a fork of [tsl0922/ttyd](https://github.com/tsl0922/ttyd) that turns the classic
"share your terminal over the web" tool into a practical **phone-and-tablet terminal** for driving
`tmux`, `claude`, `codex`, and other TUIs from a browser.

It keeps everything the upstream binary does and layers on a custom front-end plus an operational
deploy kit:

- 📱 **On-screen virtual keyboard (vkbd)** — grouped, scalable keys with Ctrl/Alt/arrows, `tmux`
  controls, and one-tap Claude/Codex command shortcuts (`/resume`, `/rewind`, `/compact`, …).
- 🗂 **Multi-tab terminal UI** — several sessions in one browser tab, an auto-hiding overlay bar,
  and per-tab sleep/wake with auto-reconnect on mobile.
- 📋 **Copy & paste that actually works on mobile** — OSC 52 → `execCommand` → tap-to-copy sheet
  fallback for plain-HTTP origins, touch select-mode, and a floating copy tooltip.
- 📎 **File paste & drop into Claude Code and Codex** — paste a screenshot, or drag in PDFs, CSVs,
  archives, several at once: each lands in a private temporary file keeping its name and extension,
  and every path is referenced directly in the agent; no desktop, clipboard, or X server required.
- 🔀 **URL-based session routing** — `?arg=work`, `?arg=claude&arg=dev`, `cwd:` modifiers, etc.,
  auto-attach to named `tmux`/`screen` sessions.
- 💾 **Sessions that survive a reboot** — tmux window/pane layout is saved and restored, the tab
  list lives on the server rather than in one browser, and `claude`/`codex` panes come back into
  the conversation they were in instead of an empty one.
- 🛠 **Deploy layer** — start/stop/status scripts that run a localhost-only ttyd backend behind a
  public vkbd UI.

> The upstream PTY/WebSocket protocol remains intact. Fork additions live in the C HTTP backend,
> the `html/` front-end, and the `deploy/` operational layer.

![screenshot](screenshot.gif)

# Fork features

| Area | What ttyd-pro adds |
|------|--------------------|
| Virtual keyboard | Grouped/scalable keys, tmux scroll & copy-mode controls, Claude/Codex slash-command shortcuts, custom buttons, Android/iOS input fixes |
| Tabs | Multi-tab UI, auto-hide overlay bar, per-session tab groups, new tabs inherit the active tab's `cwd:`, per-tab sleep/wake, server-side tab layout shared across devices (`--tabs-file`). What the browser keeps for one server (tab layout, saved credential, drafts) is keyed by the page's path, so several ttyd-pros behind one origin (`--base-path`, a proxy) never mix their tabs |
| Mobile | Auto-reconnect on tab re-activation, client-side auth-token persistence, no leave-site alert (tmux persists) |
| Auth | One password prompt per 30 days instead of one per browser restart — a successful login gets a `HttpOnly` session cookie that survives a ttyd restart (`--auth-max-age`, `--session-file`). A front-end that already authenticated the user can skip the prompt entirely: `POST /login` mints a one-time link (see below). A reverse proxy that sends the credential on every request adds `X-Ttyd-No-Session: 1` so its requests get no session (and evict no browser login) |
| Clipboard | Reliable copy-out under tmux, touch select mode, floating selection tooltip, Claude/Codex file paste-in (any type, multi-file, drag & drop) |
| tmux | Mouse-driven pane switching, drag-to-copy, wheel/prefix scroll into copy-mode, buffer→clipboard keys |
| Persistence | Pane layout restored after a reboot (resurrect/continuum, installed automatically), agent panes resumed into their own `claude`/`codex` session |
| Detachable sessions | `--persist`: closing the tab detaches instead of killing the shell, reconnecting replays recent output, several tabs can share one session — natively, on Windows too (ConPTY). `--session-router` reads the `ttyd-session.sh` URL grammar (`name:`, `cwd:`, `claude:`/`codex:`, `restart`, …) without bash or tmux. See [Persistent sessions](#persistent-sessions) |
| Deploy | One-command start of backend + UI, headless file-upload bridge, VPS bootstrap |

The `deploy/` directory has its own [README](deploy/README.md) covering the runtime architecture,
clipboard internals, session routing, and persistence in depth.

# Upstream features (inherited)

- Built on top of [libuv](https://libuv.org) and [WebGL2](https://developer.mozilla.org/en-US/docs/Web/API/WebGL_API) for speed
- Fully-featured terminal with [CJK](https://en.wikipedia.org/wiki/CJK_characters) and IME support
- [ZMODEM](https://en.wikipedia.org/wiki/ZMODEM) ([lrzsz](https://ohse.de/uwe/software/lrzsz.html)) / [trzsz](https://trzsz.github.io) file transfer support
- [Sixel](https://en.wikipedia.org/wiki/Sixel) image output support ([img2sixel](https://saitoha.github.io/libsixel) / [lsix](https://github.com/hackerb9/lsix))
- SSL support based on [OpenSSL](https://www.openssl.org) / [Mbed TLS](https://github.com/Mbed-TLS/mbedtls)
- Run any custom command with options
- Basic authentication support and many other custom options
- Cross platform: macOS, Linux, FreeBSD/OpenBSD, [OpenWrt](https://openwrt.org), Windows

# Install

The release installer is user-scoped: it writes to `~/.local/bin` and never invokes `sudo`.
Running the same command again updates the existing binary. The custom web UI is embedded in the
binary, so this is the complete CLI installation rather than a reduced client.

macOS or Linux:

```bash
curl -fsSL https://raw.githubusercontent.com/vannguyen799/ttyd-pro/main/install.sh | sh
```

Windows PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -c "irm https://raw.githubusercontent.com/vannguyen799/ttyd-pro/main/install.ps1 | iex"
```

Then start a writable terminal, for example:

```bash
ttyd-pro -W bash
```

## User-scoped auto-update

Auto-update is opt-in. It installs a daily job owned by the current user—systemd user timer on
Linux, LaunchAgent on macOS, or Task Scheduler on Windows. It downloads only published GitHub
Release assets and verifies `SHA256SUMS`. No root task or `sudo` rule is created.

macOS or Linux:

```bash
curl -fsSL https://raw.githubusercontent.com/vannguyen799/ttyd-pro/main/install.sh | sh -s -- --auto-update
```

Windows PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -c "& ([scriptblock]::Create((irm 'https://raw.githubusercontent.com/vannguyen799/ttyd-pro/main/install.ps1'))) -AutoUpdate"
```

On macOS/Linux, the updater atomically replaces the installed file; a running ttyd process keeps
using its current version until it is restarted, so the job does not kill live terminal/tmux
sessions. Windows skips unchanged releases too; a running `ttyd-pro.exe` cannot be overwritten,
so the installer renames it aside (`ttyd-pro.exe.old-*`, put back if the install fails) and the
running ttyd keeps it until it is restarted; later runs delete the copies nothing uses any more.
Use `--disable-auto-update` (or
`-DisableAutoUpdate` on Windows) to remove the job.

# Deploy quick start

For a source checkout or a managed VPS service, use the deploy kit. One process serves everything
— the vkbd UI, the terminal WebSocket and file paste:

```bash
bash deploy/scripts/start-ttyd.sh
```

```
══════════════════════════════════════════════════════════════
  WEB TERMINAL READY
══════════════════════════════════════════════════════════════

  URL: http://localhost:10090       # public vkbd UI (the one you open)

  Username: user
  Password: abc12345

  Stop: bash deploy/scripts/stop-ttyd.sh
══════════════════════════════════════════════════════════════
```

Port **10090** is the only one to expose or tunnel; pass `-b 127.0.0.1` to keep ttyd local and put
a tunnel or reverse proxy in front. See [deploy/README.md](deploy/README.md) for options, session
routing, file paste, and persistence.

To have it come back on boot, install the systemd unit — it runs the same script in the foreground,
and restarts leave live tmux sessions untouched:

```bash
sudo bash deploy/scripts/install-systemd.sh
```

On a fresh Ubuntu VPS, `bash deploy/scripts/setup-ubuntu-vps.sh` installs OS build dependencies,
builds, and starts everything in one shot. That VPS bootstrap uses `sudo` for `apt` and
`/usr/local/bin`; use the release installer above when a user-scoped binary is what you want.

# Publishing a release

GitHub Actions builds Linux, macOS, and Windows binaries, publishes them with `SHA256SUMS`, and
publishes multi-architecture container images to this repository's GHCR namespace.

To publish a new CLI version, update `project(ttyd VERSION ...)` in `CMakeLists.txt` (and the
matching `version` in `html/package.json`), commit, push the `vMAJOR.MINOR.PATCH` tag, then start
the workflow explicitly:

```bash
git tag v1.13.0
git push origin v1.13.0
gh workflow run release.yml -f tag=v1.13.0
```

**Check that the tag actually started a run, and dispatch if it didn't.** `release.yml` declares
`on: push: tags`, and push triggers do work here — a branch push and a tag push were both verified
to fire workflows on 2026-08-21. But Actions has silently dropped events in this repository before:
v1.10.0's tag produced no run at all and was never published, and its manually dispatched run then
sat queued for 56 hours without starting. v1.8.0, v1.9.0 and v1.11.0 were all published by
`workflow_dispatch` in the end. The workflow reads `inputs.tag || github.ref_name`, so the
dispatched form builds the same tag — it is the reliable path when the tag push comes up empty.

```bash
gh run list --limit 3    # a release run should appear within a minute of the tag push
```

The dispatched run checks out the default branch, and its first step fails the build unless the
tag matches `project(ttyd VERSION ...)` — so push the version-bump commit to `main` before
dispatching.

The public installer starts working after that release workflow completes. Releases are not
drafts; the newest semantic-version tag becomes GitHub's latest release.

# Build from source

## Backend (ttyd binary)

Standard CMake build, same as upstream:

```bash
mkdir build && cd build
cmake ..
make && sudo make install
```

See the upstream [build instructions](https://github.com/tsl0922/ttyd#build-from-source) for
dependencies (libwebsockets, libuv, json-c, OpenSSL/Mbed TLS).

## Front-end (vkbd UI)

The custom UI lives in `html/` and compiles to the embedded `src/html.h`.

> **NOTE:** Node.js 20+ and pnpm are required. Corepack can provide the pinned pnpm version.

```bash
cd html
corepack enable
pnpm install
pnpm build     # builds the UI and inlines it into ../src/html.h
```

For UI development, run `pnpm start` (webpack dev server) against a running `ttyd bash`.

# Usage

## Command-line Options

```
USAGE:
    ttyd [options] <command> [<arguments...>]

OPTIONS:
    -p, --port              Port to listen (default: 7681, use `0` for random port)
    -i, --interface         Network interface to bind (eg: eth0), or UNIX domain socket path (eg: /var/run/ttyd.sock)
    -U, --socket-owner      User owner of the UNIX domain socket file, when enabled (eg: user:group)
    -c, --credential        Credential for basic authentication (format: username:password)
    -H, --auth-header       HTTP Header name for auth proxy, this will configure ttyd to let a HTTP reverse proxy handle authentication
    -u, --uid               User id to run with
    -g, --gid               Group id to run with
    -s, --signal            Signal to send to the command when exit it (default: 1, SIGHUP)
    -w, --cwd               Working directory to be set for the child program
    -a, --url-arg           Allow client to send command line arguments in URL (eg: http://localhost:7681?arg=foo&arg=bar)
    -W, --writable          Allow clients to write to the TTY (readonly by default)
    -t, --client-option     Send option to client (format: key=value), repeat to add more options
    -T, --terminal-type     Terminal type to report, default: xterm-256color
    -O, --check-origin      Do not allow websocket connection from different origin
    -m, --max-clients       Maximum clients to support (default: 0, no limit)
    -o, --once              Accept only one client and exit on disconnection
    -q, --exit-no-conn      Exit on all clients disconnection
    -B, --browser           Open terminal with the default system browser
    -I, --index             Custom index.html path
    -b, --base-path         Expected base path for requests coming from a reverse proxy (eg: /mounted/here, max length: 128)
        --cookie-partitioned  Send the login cookie as SameSite=None; Partitioned over https, so it works with ttyd in a cross-site iframe (env: TTYD_COOKIE_PARTITIONED=1)
        --persist           Keep the command running in a named session when its clients disconnect; reconnecting re-attaches and replays recent output, several clients may share a session (on Linux, tmux remains the more durable choice)
        --persist-buffer    Output kept per session and replayed on attach, suffix k/m (default: 1m)
        --persist-idle      Close a session after it has had no client this long, suffix s/m/h/d (default: 1d, use `0` to never close)
        --session-router    With --persist and --url-arg: read the URL args like ttyd-session.sh (name:<session>, cwd:<dir>, claude[:<args>], codex[:<args>], idle:<time>, noreap, restart)
    -P, --ping-interval     Websocket ping interval(sec) (default: 5)
    -6, --ipv6              Enable IPv6 support
    -S, --ssl               Enable SSL
    -C, --ssl-cert          SSL certificate file path
    -K, --ssl-key           SSL key file path
    -A, --ssl-ca            SSL CA file path for client certificate verification
    -d, --debug             Set log level (default: 7)
    -v, --version           Print the version and exit
    -h, --help              Print this text and exit
```

Read the example usage on the upstream [wiki](https://github.com/tsl0922/ttyd/wiki/Example-Usage).

### One-time login links

A front-end that has already authenticated someone should not make them type
ttyd's password again. Ask ttyd for a link instead — the request needs the
password (or a live session cookie), so it gives away nothing the caller could
not already do:

```console
$ curl -s -u user:secret -X POST http://127.0.0.1:7681/login
{"token": "9f3c…", "url": "/login?t=9f3c…", "expires_in": 120}
```

Then send the browser to that URL and it lands logged in:

```
https://ttyd.example.com/login?t=9f3c…&r=/?arg=cwd:/srv/app
```

The token buys exactly one login and expires in two minutes, so it is safe to
put in a redirect but useless in a log or a browser history. Only a `GET`
redeems it, so a link preview or mail scanner firing `HEAD` at the URL cannot
burn the link before the person clicks it.

Optional `r=` picks where to land afterwards and must be a plain absolute path
on this server — a scheme, a `//host` shorthand or a control character falls
back to the index. Percent-encode it if the target carries more than one
argument, or the `&` ends the value and the rest is silently dropped:

```
https://ttyd.example.com/login?t=9f3c…&r=%2F%3Farg%3Dcwd%3A%2Fsrv%2Fapp%26arg%3Dname%3Aapi
```

Basic auth keeps working underneath, so the terminal is still reachable when
whatever issues these links is down. The endpoint needs the session cookie to
be what gets a request in, so it answers `404` under `--auth-max-age 0` (no
cookies) and under `--auth-header` (a proxy decides, and it will not look at
ttyd's cookie).

**Embedding in another site.** The login cookie is `SameSite=Lax`, which a
browser never sends from inside a cross-site `<iframe>` — the link logs in, and
the very next request inside the frame is asked for the password again. Start
ttyd with `--cookie-partitioned` (or `TTYD_COOKIE_PARTITIONED=1` in its
environment, which a launcher can set without knowing whether the binary is new
enough to accept the flag) and a login over https gets `SameSite=None; Secure;
Partitioned` instead. Partitioned (CHIPS) means the browser files the cookie
under the top-level site that framed ttyd, so a page on any other site starts
from an empty jar. Over plain http the cookie stays `Lax`: browsers refuse
`SameSite=None` without `Secure`. ttyd needs to see the https — either TLS of its
own or `X-Forwarded-Proto: https` from the proxy in front. Browsers that block
third-party cookies outright and do not honour `Partitioned` (Safari) still
prompt inside the frame.

**What the browser receives is a full login, not a scoped one.** A logged-in
page reads `/token` to get the credential it replays on reconnect, so whoever
opens the link ends up holding the same password anyone typing it would — the
"one-time" part is about the *link*, not about what it grants. Send links only
to people you would give the password to.

### Persistent sessions

Upstream ttyd starts one process per WebSocket and kills it when the socket
closes. On Linux this fork gets persistence from tmux instead
(`deploy/scripts/ttyd-session.sh`), and **that remains the recommended setup
there**: tmux sessions survive a ttyd restart, and with resurrect/continuum a
reboot. `--persist` is for hosts without tmux — Windows above all — and keeps
sessions inside ttyd itself, so they last as long as the ttyd process does.

```console
ttyd -W -c user:secret --persist --url-arg --session-router powershell.exe
```

- Closing a tab **detaches**. The process keeps running, and its last
  `--persist-buffer` bytes of output (1 MiB by default) are replayed to whoever
  attaches next — after a terminal reset and the terminal modes in force where
  the replay starts (bracketed paste, mouse reporting, alternate screen), so a
  replay that begins mid-stream still behaves. A full-screen program is nudged
  to redraw.
- **Several clients** can attach to one session. All of them see the output and
  any of them can type; the terminal size follows whichever client most
  recently typed or resized.
- **Flow control** is per client. The PTY is read as long as at least one
  client keeps up, so a single client still throttles the program as before,
  while a slow or backgrounded tab cannot freeze the session for the others.
  A client that falls behind by more than the buffer is not dropped: it is
  reset and replayed from the buffer, as a reconnect would.
- A session with no client is closed after `--persist-idle` (default 1 day,
  `0` = never). When its process exits on its own, its clients are closed and
  the session is gone.
- Without `--session-router` every client shares one session, `main`.
  `--once` and `--exit-no-conn` still end everything with the last client;
  `--max-clients` counts connections, as before.

With `--session-router` (requires `--url-arg`) the URL args select the session
using the grammar of `ttyd-session.sh`, so the same links work on either setup:

| Arg | Effect |
|-----|--------|
| `name:<name>` | Session to attach to (default `main`); also accepted positionally, as `<name>`, `tmux <name>` or `screen <name>`. Only `[A-Za-z0-9._-]` is kept, at most 64 characters |
| `cwd:<dir>` | Working directory of a **new** session; `~` is expanded. A directory that does not exist falls back to the home directory, with a notice in the terminal |
| `claude[:<args>]`, `codex[:<args>]` | A **new** session runs that agent instead of the command, with `<args>` split like a shell would (quotes keep spaces). It is looked up in `~/.local/bin`, then `PATH`, and run without a shell; when it exits, the session carries on with the command. On Windows only an `.exe` is run — an npm `.cmd` shim would hand the arguments to `cmd.exe` |
| `restart` | Kill the named session and start it again from this URL (the UI's *Restart session* button) |
| `idle:<time>`, `noreap` | This session's own idle timeout, or none at all; sticky across later opens |

`GET /sessions` (same authentication as the rest) lists the live sessions as
JSON — `name`, `cwd`, `command`, `clients`, `pid`, `createdAt`, `lastActivity`
(epoch milliseconds). Processes get `TTYD_SESSION=<name>` in their environment.

## Browser Support

Modern browsers, See [Browser Support](https://github.com/xtermjs/xterm.js#browser-support).

# Credits

ttyd-pro is built on [tsl0922/ttyd](https://github.com/tsl0922/ttyd) by Shuanglei Tao and
contributors. All upstream copyrights remain with their authors.

# License

MIT — see [LICENSE](LICENSE).
