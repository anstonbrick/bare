# bare

An agent harness with **no system prompt**. The model gets your prompt and one tool, `bash`. That is all.

```
bare "fix this"
```

It runs until the model answers without calling a tool, then prints that answer to stdout. No TUI, no assistant persona, no
permission prompts, no plan mode, no memory, no plugins. About 600 lines of C++, a 60 KB binary.

## ⚠️ WARNING: run this in a sandbox

**bare has no safeguards.** Every command the model writes is executed immediately, as you, with your full privileges, with
no confirmation, no timeout, no step limit and no filtering (unless you set the limits below). A model can and sometimes will `rm -rf` things, overwrite files,
leak secrets, push to remotes, or fill your disk.

**You MUST run bare inside a sandbox** (a container, a VM, `bwrap`, a throwaway user on a throwaway machine) and give it only
what you are willing to lose. Do not run it on a machine or account you care about.

**There is no warranty, and the authors are not responsible if your system is damaged or destroyed, your data is lost or
leaked, or your API bill explodes.** You run this entirely at your own risk. See [LICENSE](LICENSE).

The model can read anything you can, **including `~/.config/bare/env` and so your API key.** bare hides the key from the
environment, not from the filesystem. Keep the config out of the sandbox (see below) and use a key with a spending limit.

A minimal throwaway sandbox with bubblewrap (read-only system, scratch home, network on, only the current directory writable):

```
bwrap --ro-bind / / --dev /dev --proc /proc --tmpfs /tmp --tmpfs "$HOME" --bind "$PWD" "$PWD" \
      --share-net --unshare-pid --die-with-parent -- bare "fix this"
```

(`--tmpfs "$HOME"` hides your home, so install bare outside it, such as `/usr/local/bin`, and pass the settings as `BARE_*`
environment variables or point `BARE_DIR` at a directory you also bind in.)

## Build

Needs Linux (it uses `pidfd_open`, `posix_spawn` and `getrandom`), a C++20 compiler, and libcurl with headers
(`libcurl4-openssl-dev` on Debian/Ubuntu, `libcurl-devel` on Fedora, `curl.dev` on Nix).

```
make
sudo make install        # or: cp bare ~/.local/bin/
```

## Configure

There is no setup command. Edit two plain text files by hand. Both are `KEY=VALUE` lines, `#` starts a comment.

`~/.config/bare/config` (see [`config.example`](config.example)):

```
BASE_URL=https://api.openai.com/v1
MODEL=gpt-5
EFFORT=high
```

`~/.config/bare/env` (see [`env.example`](env.example)), kept apart from the config so you can lock it down with `chmod 600`:

```
API_KEY=sk-...
```

| key | meaning |
|---|---|
| `BASE_URL` | **required.** Any OpenAI-compatible chat-completions server. bare POSTs to `$BASE_URL/chat/completions`. |
| `MODEL` | **required.** Sent as `model`. |
| `API_KEY` | Sent as `Authorization: Bearer ...`. Leave it out for servers that need none. |
| `EFFORT` | Sent as `reasoning_effort`. Leave it out, or set `none`, to send nothing. |
| `VERBOSE` | `1` prints each command to stderr as it runs. |
| `LOG` | Path of a JSONL transcript to write (one line per request, tool result, and so on). |
| `CMD_TIMEOUT` | Seconds a command may run before its shell is killed (only the shell: a `make` it started keeps running). Default `0` = no limit. |
| `HTTP_TIMEOUT` | Seconds one model request may take. A request that times out is not retried. Default `0` = no limit. |
| `MAX_STEPS` | Stop with an error after this many model requests. Default `0` = no limit. |
| `PARALLEL` | `0` runs the tool calls of one turn one after another instead of at the same time. |

Any key can also be set as an environment variable with a `BARE_` prefix (`BARE_MODEL=... bare "fix this"`), which wins over the
files. `BARE_DIR` moves the config directory (default `$XDG_CONFIG_HOME/bare`, else `~/.config/bare`). bare removes every
`BARE_*` variable from the environment before it runs any command, so the model cannot read your key with `env`.

## Use

```
bare "fix this"
bare find the failing test and fix it        # arguments are joined, quotes are optional
echo "summarize ./notes" | bare              # no arguments: the prompt is read from stdin
```

Exit status is 0 when the model gave a final answer and 1 on an error.

## What it does, exactly

- The first message of the conversation is your prompt. There is no system or developer message.
- One tool is offered: `bash`, which runs `sh -c <command>` in the current directory with stdin closed, and returns combined
  stdout and stderr followed by `[exit N]`. Output longer than 30,000 bytes keeps the first and last 15,000. A command that
  runs past `CMD_TIMEOUT` has its shell killed and the result says so.
- If the model asks for several tool calls in one turn, they run at the same time and the results go back in order.
- The assistant message goes back to the server exactly as it came (every non-null field, so `reasoning_content` and
  similar survive), and a reply that was cut off (`finish_reason: length`) is an error, not an answer.
- A background process a command leaves behind keeps a working stdout: bare keeps reading and discarding it.
- Transport errors, 429 and 5xx are retried up to 3 times (not timeouts). Other errors end the run.

## Not included (on purpose)

No streaming (a slow reply through a proxy with a short idle timeout can fail), no context trimming (a very long run ends
when the server rejects the request), no persistent shell (each command is a fresh `sh -c`), no `--flags` other than `-h`.

## Why it is fast

One libcurl handle serves the whole run, so the TCP and TLS connection is kept alive (HTTP/2 where offered). The request body
is appended to each turn instead of being rebuilt. Commands start with `posix_spawn`, and a command counts as finished when its
shell exits (via a pidfd), so a backgrounded process holding the pipe open cannot hang a turn.

## License

[MIT](LICENSE). No warranty of any kind.
