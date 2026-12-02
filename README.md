# QuietClaude

QuietClaude starts Claude Code without the startup banner. No logo, no version line, no model
line, no working directory line. You get the prompt and nothing else, and whatever was on your
screen before stays there.

Everything else Claude Code prints comes through as it is. Trust prompts, settings warnings, the
first-run setup, notices, the whole interface. QuietClaude only removes the three banner lines.

Claude Code has no option to turn the banner off (see issues
[#21210](https://github.com/anthropics/claude-code/issues/21210) and
[#2254](https://github.com/anthropics/claude-code/issues/2254)). This is the missing switch.

## Install

One line, Linux or macOS:

```sh
curl -fsSL https://quietclaude.com/install.sh | sh
```

The script downloads the release for your machine, checks it against `SHA256SUMS`, and puts it in
`/usr/local/sbin` as `claude` with a `qc` link next to it, plus `qc-memory` (about 2 MB, see
[Memory](#memory)). To leave `qc-memory` out, end the line with `sh -s -- --no-memory`. It asks for `sudo` only for that last
copy. To avoid `sudo`, pick a folder you own:

```sh
curl -fsSL https://quietclaude.com/install.sh | PREFIX="$HOME/bin" sh
```

Prefer to do it by hand? Download the file for your machine from the
[latest release](https://github.com/QuietClaude/cli/releases/latest) and check it against
`SHA256SUMS`. Then put it somewhere in your `PATH` ahead of Claude Code's own `claude`:

```sh
chmod +x quietclaude-linux-x86_64
sudo mv quietclaude-linux-x86_64 /usr/local/sbin/claude
sudo ln -s /usr/local/sbin/claude /usr/local/sbin/qc
hash -r
claude --version
```

Files are named `quietclaude-linux-x86_64`, `quietclaude-linux-arm64`,
`quietclaude-darwin-x86_64` and `quietclaude-darwin-arm64`.

Claude Code's own `claude` may still win if it sits earlier in your `PATH`. In that case add an
alias to your shell profile:

```sh
alias claude=/usr/local/sbin/claude
```

### Build it yourself

You need a C compiler and `make`. Linux and macOS are supported.

```sh
make
sudo make install
```

`make install` copies the binary to `/usr/local/sbin/claude` and adds a `qc` link next to it. You
can change the location with `PREFIX`, `DEST`, `ALIAS` (set it empty to skip the link) and
`SOURCE`:

```sh
PREFIX="$HOME/bin" make install
```

## Uninstall

One line, the same way you installed:

```sh
curl -fsSL https://quietclaude.com/uninstall.sh | sh
```

It removes the `claude` launcher, the `qc` link and `qc-memory`, and nothing else. Before it deletes a `claude`
it checks that the file is QuietClaude, so Claude Code's own `claude` is never touched. Afterwards
the name `claude` goes back to Claude Code. If you added an alias for it to your shell profile,
remove that line yourself.

If you installed into a folder of your own, name it again:

```sh
curl -fsSL https://quietclaude.com/uninstall.sh | PREFIX="$HOME/bin" sh
```

To see what it would remove without removing anything, add `DRY_RUN=1` the same way. It uses
`sudo` only when the folder is not yours to write to.

QuietClaude Pro keeps its licence, profiles and sync files in `~/.quietclaude`. The script leaves
that folder alone and tells you how to delete it. Pro profiles hold separate Claude logins, so
check before you remove it. Your memories are in the same folder, in `~/.quietclaude/memory`. If you
ran `qc memory setup`, the script prints `claude mcp remove --scope user qc-memory`, which takes
`qc-memory` out of Claude Code. From a clone, `make uninstall` runs the same script.

Once `qc` is installed you can also ask it to remove itself:

```sh
qc uninstall
```

It removes the launcher, the `qc` link, `qc-memory` and the Pro program (`~/.quietclaude/pro`), and it
keeps your Pro licence, profiles, sync files and memories. `qc uninstall --dry-run` shows what it would remove first.
`qc uninstall --purge` also deletes `~/.quietclaude`, after you type `yes`; add `--yes` to skip the
question when there is no terminal. It never asks for `sudo` on its own: when the folder is not
yours to write to, it prints `sudo qc uninstall` and stops. It only works under the name `qc`, so
`claude uninstall` still goes to Claude Code. Versions before 0.3.1 do not have this command; use
the script above.

## Updating

The free launcher does not update itself. Run the install line again and you have the newest
version.

`qc update` is part of QuietClaude Pro. With Pro installed it runs `qc pro update`, which checks
your licence and then replaces the Pro program with the newest signed release. Without Pro it
tells you how to get Pro and how to update the free launcher by hand. Do not run it with `sudo`:
Pro keeps its files in your home folder, and `qc update` stops if you try. `claude update` is
not touched; it still goes to Claude Code.

## Use

Run `claude` or `qc` the way you always have. Every argument goes straight to Claude Code.

```sh
qc
qc --model opus
qc -p "summarise this repository"
claude update
```

`claude --version` shows which launcher is running, the Pro version when Pro is installed, and
which Claude Code it found. Claude Code's own version follows:

```
QuietClaude 0.5.1
  launcher:     /usr/local/sbin/claude
  pro:          0.3.0 (~/.quietclaude/pro)
  claude code:  /home/you/.local/bin/claude
2.1.304 (Claude Code)
```

When the output is not a terminal, for example `claude -p "..." | cat` or a script, QuietClaude
steps aside and runs Claude Code directly.

## How it finds Claude Code

In this order:

1. `QUIETCLAUDE_CLAUDE_PATH`, if set.
2. `~/.local/bin/claude`, unless that is QuietClaude itself.
3. `~/.local/bin/claude.real`.
4. The first `claude` in your `PATH` that is not QuietClaude.

If nothing is found it tells you and exits with status 127.

## Settings

| Variable | What it does |
|---|---|
| `QUIETCLAUDE_CLAUDE_PATH` | Use this Claude Code binary and skip the search. |
| `QUIETCLAUDE_DEBUG=1` | Print what was removed, and when the watch stopped, on stderr. |
| `QUIETCLAUDE_PRO_PATH` | Where the Pro binary lives, if not `~/.quietclaude/pro`. |

Exit status is Claude Code's own. If Claude Code is killed by a signal you get 128 plus the signal
number. 127 means Claude Code was not found. 1 means QuietClaude itself failed, with one line on
stderr saying what went wrong.

## How it works

QuietClaude runs Claude Code inside a pseudoterminal and passes bytes between it and your
terminal. For the first few seconds it watches Claude Code's output for the banner block: three
lines that start with the logo colour and end with the banner's line ending. When it sees that
block it drops it. The watch window extends with every key you press, because the banner can come
after a dialog that waits for you. It opens again after a window resize, because Claude Code
redraws the banner then.

Nothing is ever held back for long. Bytes that cannot be part of a banner go to your terminal at
once, and anything undecided is released after 200 ms.

Before starting Claude Code, QuietClaude sets `CLAUDE_CODE_DISABLE_ALTERNATE_SCREEN=1` so the
banner lands on the normal screen, and `CLAUDE_CODE_DISABLE_MOUSE_CLICKS=1` because the bridge is
meant for the keyboard.

## Tests

```sh
make test
```

The tests replay real Claude Code output recorded in `tests/fixtures/` through the filter, whole
and one byte at a time, and compare the result with `tests/expected/`. `tests/pty_check.py` runs
the built binary in a pseudoterminal and checks that the banner is gone and the rest is intact.

## Memory

`qc-memory` gives Claude Code a long-term memory that stays on your computer. Claude saves facts,
decisions and preferences in it and looks them up in later sessions. It is off until you turn it
on:

```sh
qc memory setup
```

This shows and then runs Claude Code's own `claude mcp add` command, so Claude Code starts
`qc-memory` in every session. `qc memory setup --remove` takes it out again. QuietClaude changes
Claude Code's settings only here, and only after you say yes.

The memories are in `~/.quietclaude/memory/default.db`, a SQLite file only you can read. Nothing
leaves your computer. To see and delete them yourself:

| Command | What it does |
|---|---|
| `qc memory search <words>` | memories that contain these words |
| `qc memory show <id>` | every field of one memory |
| `qc memory forget <id>` | deletes one memory, after asking |
| `qc memory stats` | where the file is and how many memories it holds |
| `qc memory export <file>` / `import <file>` | a JSON copy, for a backup or another computer |

Search is by keywords, with word stems, ranked with each memory's importance. There is no
meaning-based search, so a memory is found by the words it contains. Content that looks like a key,
token or password is refused. The tools have the same names as the Mnemosyne memory server, so the
same prompts work with either.

## Pro

The free launcher stays free and open source. QuietClaude Pro is a separate paid program that adds
profiles for several Claude Code accounts, a header line you choose instead of the banner, config
sync between your machines, updates with `qc update`, and other model providers. Buy it at
[quietclaude.com/pro](https://quietclaude.com/pro).

Other model providers: some providers offer an API that works like Anthropic's, so Claude Code can
run on their models. With Pro, `qc provider add` saves your own key for such a provider (it asks for
the key without showing it, checks it with one short request, and keeps it in a file only you can
read), and `qc +<name>` starts one Claude Code session on that provider. Your Claude Code settings
are not changed. Plain `qc` stays on Anthropic: to use a provider without `+<name>`, give it a
profile (`qc @<name>`), and `qc default` brings plain `qc` back to the default profile.
By default every such session says which provider it uses when it starts. Only providers with an Anthropic-compatible API work; QuietClaude does not
translate between API formats. Anthropic does not support Claude Code on other providers' models,
so features such as Remote Control are off in those sessions.

Memory with Pro: `qc memory` adds a menu to connect a memory server you run (such as Mnemosyne) or
use `qc-memory`, a memory per profile, memory turned off for chosen providers, and reminders that
make Claude look up the memory when a session starts. With Pro, `qc memory setup` wires
`qc-memory` into each session instead of changing Claude Code's settings.

To install it, run this and type the licence key from your Gumroad receipt when asked:

```sh
qc pro install
```

It works out your system, checks the key, downloads the right Pro build, verifies it and installs
it in `~/.quietclaude`. The key does not show as you type. To skip the question, use
`qc pro install --key - < keyfile`. If you already have the downloaded file, `qc pro install <file>`
installs from it. A key saved by an earlier install is used without asking.

Once Pro is installed, `qc` hands the Pro commands and every normal launch over to it, so your
default profile and header apply. If Pro cannot start, `qc` says so and starts Claude Code anyway.
`qc --version` stays with the free launcher.

## Licence

MIT. See `LICENSE`.
