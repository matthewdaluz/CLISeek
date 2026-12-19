# CLISeek

CLISeek is a portable C++20 terminal client for DeepSeek on x86-64 Linux. It streams replies, saves conversations locally, and can run Bash commands when you enable them.

## Start a chat

1. Extract `CLISeek-linux-x86_64.tar.gz` into a private, writable folder. Keep the whole folder together when moving it.
2. Get a [DeepSeek API key](https://platform.deepseek.com/api_keys). Open `CLISeek/apikey.conf` in a text editor and paste the key after `api_key=`, without quotes. Never paste your key into chat.
3. Run `./CLISeek/CLISeek` as your usual user. Choose **1** to start chatting. Choose **3** to change the model or **4** to change reasoning effort.

The portable executable includes its libraries. It uses Linux procfs and the system CA certificates for HTTPS. Commands require Bash and GNU coreutils, including `/usr/bin/timeout`. Root commands also require sudo. Use a filesystem that supports Linux permissions.

CLISeek sends prompts and conversation context to DeepSeek. API usage can incur charges. The model menu uses [DeepSeek's model list](https://api-docs.deepseek.com/api/list-models/) and falls back to Flash and V4 Pro if discovery fails. The initial choice is Flash with High reasoning. The reasoning menu offers Off and the selected model's [supported effort levels](https://api-docs.deepseek.com/guides/thinking_mode/).

## In a conversation

| Input | Action |
| --- | --- |
| `/multi` | Start multiline input. Finish with `/send` or discard with `/cancel` on a separate line. |
| `/model`, `/reasoning` | Change the current chat and the default for new chats. |
| `/commands` | Change command permissions for the current chat. |
| `/new`, `/menu`, `/exit` | Start fresh, return to the menu, or quit. |
| `/help` | List chat commands. |
| Ctrl+C | Interrupt generation or a running command. Completed system changes remain in effect. |

Use **Chat history** to read, resume, rename or delete a conversation. Each chat has a readable `.txt` transcript and a `.json` file for resuming. JSON also holds reasoning data required for [tool calls](https://api-docs.deepseek.com/guides/tool_calls/), commands and shared results. Renaming changes the title. The filenames use a timestamp and unique suffix. Deleting removes both files. If a JSON file becomes unreadable, try viewing its transcript.

## Command permissions

**Start with Manual.** Use `/commands` in chat or choose **5** in the main menu to start a chat with a specific mode.

You can chat and request actions in the same session. CLISeek keeps Bash unavailable for common standalone greetings and message checks such as **Message Test**. For other messages, it asks DeepSeek to answer directly unless your request needs access to your machine. For example, “What does echo do?” calls for an explanation, while “Run echo hello in Bash” requests execution. The model can misinterpret requests, so use Manual when you want to check its choices.

| Mode | What happens |
| --- | --- |
| Disabled | No command tool is offered. This is the default on startup, new chats and resume. |
| Manual | Inspect each script before running it. Decide separately whether to save and send its output. Press Enter to decline either prompt. |
| Auto-approve all | Type `AUTO` to let DeepSeek run commands and receive captured results without review for this chat session. Includes enabled sudo commands. |

**Commands have real access to your system.** A Bash script can delete files, read your API key, access the network, or send data independently of CLISeek's result prompt. Untrusted content in files or command output may influence the model. Exact API key matches are masked in captured output, but this cannot protect other secrets or encoded data. Use a disposable environment for untrusted tasks. Only enable automatic approval if you accept those risks.

Each request runs in a fresh, noninteractive Bash shell in the directory where you launched CLISeek. To work in a project, change to that directory and start CLISeek by its absolute path. Directory and variable changes last for one script. Pipelines, redirection and multiline scripts work. Put related commands together when they need shared state.

CLISeek displays each requested script, exit status, and up to 64 KiB each of stdout and stderr. A turn allows up to 20 commands. The default timeout is 120 seconds per script. A timeout or cancellation may leave detached processes running.

### Optional sudo

Set `enable_sudo=true` in `rootpassword.conf` and restart CLISeek to permit root requests. **Never put a password in this file.** CLISeek refuses to start as root. Ordinary commands use Linux `no_new_privs`. Root requests run via [sudo](https://man7.org/linux/man-pages/man8/sudo.8.html) with `-k` so sudo checks system policy and prompts through your terminal when authentication is required. CLISeek does not collect a sudo password. Even in auto-approval mode, sudo can prompt or deny a request.

## Local files

CLISeek creates missing files beside the executable. The configuration and history are private to your account using file permissions, and are unencrypted. Keep the folder out of public repositories and shared storage. To upgrade, unpack into a new folder and copy your configuration and `ChatHistory/` across privately.

| Path | Default |
| --- | --- |
| `apikey.conf` | `api_key=` |
| `rootpassword.conf` | `enable_sudo=false` |
| `settings.conf` | `model=deepseek-flash`, `reasoning=high`, `color=true`, `timeout_seconds=120` |
| `ChatHistory/` | Empty |

The Settings menu supports color and timeout changes (1–86400 seconds). Set `NO_COLOR` for plain text. If a request fails, check the key, account balance, network, system certificates and selected model. CLISeek never retries a command automatically after a connection failure.

## Build and test

For a portable build, run the following from the source directory as a regular user with rootless Podman, Bash, GNU tar, coreutils and gzip installed.

```sh
./packaging/release.sh
(cd dist && sha256sum -c SHA256SUMS)
```

The build downloads an Alpine toolchain and a checksum-verified curl release. It statically links musl, libcurl, OpenSSL and the C++ runtime. The script runs the tests, verifies static linkage and writes the release, source archive and checksums under `dist/`. It leaves an existing `dist/CLISeek/` untouched. Extract the new archive into a fresh directory when updating. The container base and curl archive are pinned. Alpine package revisions can change over time.

For a native developer build, install CMake 3.20+, a C++20 compiler, libcurl development files, nlohmann/json 3.10+, Python 3.9+, Bash and GNU coreutils.

```sh
cmake -S . -B build/native -DCMAKE_BUILD_TYPE=Release
cmake --build build/native -j 4
ctest --test-dir build/native --output-on-failure
./build/native/CLISeek
```

Tests use a separate executable with a local HTTP server, a simulated terminal and mock sudo. They require no API key or root privileges. The release executable connects to `https://api.deepseek.com`.

CLISeek is distributed under GPLv3. See `LICENSE` and the bundled third-party notices in `notices/` (under `packaging/` in the source).
