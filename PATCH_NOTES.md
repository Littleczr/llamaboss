# LlamaBoss 0.1.36 - Patch Notes

This release skips 0.1.32 to 0.1.35 because the Windows 0.1.31 app reported itself as 0.1.35. Going to 0.1.36 lets the update check offer it to everyone.

## Highlights

- **A modern web-style look.** The new LlamaBoss Web theme puts your messages in bubbles, shows each tool call as a one-line card that opens when you click it, and gives the message box a rounded, floating shape.
- **Make your own theme.** Import a six-color theme from a file or the clipboard. LlamaBoss works out the other colors and keeps the text readable.
- **A typing llama.** Turn on "Show the typing llama" in Settings and a llama sits on top of the message box. It thinks, uses its mouse while tools run and types while the model answers. It is off by default.

## Appearance

- The theme list is shorter: Dark, Light, System, LlamaBoss Web, Dracula, Nord, Nord Light, Retro Hi-Fi, Rose Pine Dawn, Tokyo Night and Custom.
- Ayu Mirage, Cobalt2, One Dark and Rose Pine Moon were removed. If you used one, LlamaBoss switches to the closest theme still in the list.
- A blank line now separates the model's thinking from its answer in every theme.

## Models

- The Windows installer bundles llama.cpp b13580 (was b12974), which adds Muse Glimmer 1.5 support, including images when the model's mmproj file is installed.

## Agent and chat

- In long agent chats, shortened copies of old tool calls no longer lead the model to repeat the shortened text and have its next tool call rejected.

# LlamaBoss 0.1.31 - Patch Notes

## Highlights

- **Qwen4 runs at full speed out of the box.** LlamaBoss detects Qwen4's large n-gram table and keeps it off the GPU automatically, so the model no longer spills out of VRAM.
- **Thinking you can rely on.** A new Xhigh level, a default thinking level per model, and the level you pick is remembered for that model across restarts.
- **Credential files stay private.** The built-in file tools now refuse credential files, matching what PowerShell and Python already did.

## Models and providers

- Split GGUF models (files ending in -00001-of-0000N) show as one model in the picker and are deleted together.
- Local Qwen4 uses its own thinking levels (off, low, high, xhigh).
- Set a default thinking level for each model in the provider window. The level picked on the thinking chip sticks for that model.
- Custom servers whose address ends in /v1 no longer get a doubled /v1 in the request path.
- The local server scan checks ports 8080-8099.
- The Windows installer bundles llama.cpp b12974 (was b12627), which adds Qwen4 support.

## Agent and chat

- OpenRouter chats keep their prompt cache when you send a new message, for every model rather than only Claude, which lowers cost on long chats.
- Asking the agent to open or show a folder uses the open tool. Launching explorer.exe through PowerShell silently opened Documents instead.
- PowerShell and Python tool output no longer shows raw color codes, even when a script fails to parse.
- The edit tool's diff shows only the lines that changed, with the unchanged lines as context.

## Safety

- read, grep, copy, open, edit and the other file tools refuse credential files: git credentials, the GitHub CLI token, LlamaBoss's own key stores, browser password files, Windows credential stores, SSH private keys (public .pub keys still read), and AWS, .netrc, PyPI, Hugging Face and Docker credentials. A folder search skips those files and says so.

## Reliability and diagnostics

- Exported metrics show the thinking level actually sent with each request, and which provider OpenRouter used.
- The export's Created time is shown in local time, like Exported.
# LlamaBoss 0.1.30 - Patch Notes

## Highlights

- **See what fills your context.** A new breakdown shows how the context window is being used, along with reply statistics.
- **A model list that can update between releases.** Download Models gets its list from llamaboss.com, saves it locally, and falls back to the built-in list offline.

## Models and downloads

- The models documentation shows the website catalog and explains that it can change without an app update.
- Downloads recognize an existing file of the same size. When a same-named file differs, you can keep both or replace it; a failed replacement keeps the old copy.
- When you download a projector or draft model, LlamaBoss helps put it with the model that uses it.
- Local-model tool support is checked more reliably; failed or timed-out checks are not saved as a verdict.

## Agent and chat

- Partial replies cut short by a provider remain visible, but their incomplete tool calls are not run. Reasoning-only agent replies get a retry.
- Prompt-cache reuse is more reliable across turns, and tool-step messages specify which turn they belong to.
- Context estimates and accounting for reasoning text are more accurate, including when a saved chat is reopened.

## Documents, Skills and tools

- Word text extraction handles content controls, nested tables and merged cells more consistently. ZIP extraction preserves empty folders.
- Persistent Python handles more code that relies on the session being the main module.
- Folder-qualified Skill and workflow scripts resolve within the named folder. Skill ZIP exports protect an existing destination if the export fails.
- Web-page saves and Skill files work better with non-ASCII characters in Windows user names.

## Reliability and diagnostics

- Benchmark results report when not all runs could be saved.
- Update checks compare pre-release versions more accurately.
- Exported metrics calculate average cost using only requests that report a cost; token count rounding is also corrected.

# LlamaBoss 0.1.29 - Patch Notes

## Safety

- Tools can no longer read stored credentials. `git credential fill`, `gh auth token`, Windows Credential Manager, keyring, DPAPI, `.git-credentials`, gh `hosts.yml`, LlamaBoss `secrets.json` and browser password files are refused in PowerShell, Python and script-writing tools, even when tools are approved for the chat. On the Mac, the shell tool also refuses Keychain password reads.
- The [Open] button on file chips now respects the same blocked list as the `open` tool.
- `.html` files opened by a model now open in your default browser instead of being read inline.

## Models and providers

- Add AI provider now lists models from a running llama-server (the list used to come up empty).
- The local server scan checks ports 8080–8090 and labels what it finds "local server".
- Provider window polish: clearer model counts, no stale unticked model rows, and Edit/Delete now work after you add service keys.
- LlamaBoss warns before you rename or delete a key that a provider uses.
- New Eject button in Manage Models (right-click the model pill) and an eject icon on the Project/Skills strip, to free VRAM when you need the GPU for something else. A model can't be ejected while it's working.

## Agent and tools

- Remote chats always send the native tool catalog. Before, loading a model in another window could make the next request go out without tools.
- Long chats keep their prompt cache. Once a chat needs trimming, it trims once to 85% and reuses that cut instead of trimming one item per request.
- When a reply starts with two or more read-only calls, they now run together instead of only the first.
- Models that announce a step ("I'm writing the file now…") and then stop are nudged to actually do it.
- Better recovery from malformed tool calls: invented "[elided]" markers are rejected, and arguments wrapped in an extra `"arguments"` layer are unwrapped.
- `write` creates missing parent folders.
- `read`, `read_head` and `read_range` decode UTF-16 files that start with a BOM instead of showing a hex dump.
- A tool result that arrives after its agent turn has ended is no longer added to the chat as a stray message.
- When a Python script fails on a missing package like `yaml.constructor`, LlamaBoss now suggests the right package to install (`pyyaml`).
- Python scripts blocked with HTTP 403 get a hint to use `web_fetch_url`.
- python_run_script cards show the script's arguments.

## Documents

- Many Excel and PDF fixes from a pre-release review: workbook creation, xlsx inspect/report, CSV to Excel, PDF text extraction and PDF form filling.

## Interface

- The context meter no longer counts reasoning tokens.
- Chat titles skip the "[Attached ZIP archive …]" block.

## Reliability

- Saved provider settings and API keys are written safely: a failed save no longer leaves a half-written file.
- A reminders file that can't be read no longer causes problems.
- notes_append adds to a notes file instead of overwriting it.

# LlamaBoss 0.1.27 - Patch Notes

## Highlights

- **New Add / Edit AI provider window.** One screen instead of a series of dialogs: choose Local server, OpenRouter, OpenAI, ChatGPT plan or Custom across the top, connect on the left, pick a model on the right.
- **Finds local servers for you.** Choosing Local server scans the usual ports on this PC and lists what answers (Strata, LM Studio, Ollama, another llama-server), with no key needed.
- **Photos send much faster.** Large images are scaled down before they are sent, and phone photos now arrive the right way up.
- **New theme: Retro Hi-Fi.** A cassette-deck look, with cyan for actions and amber for code and readouts.

## Models and providers

- You can set a context window for each model (for example 128K). LlamaBoss reads it from the server when the server reports one, so the context meter matches what the server actually accepts.
- Saved API keys are shown masked, with a Replace key button.
- Models with built-in MTP that also read images now keep image processing on the GPU at every context size in Settings, so reading an image takes seconds instead of minutes.

## Chat

- The code-block Copy button is now a bold, accent-coloured **[ Copy ]** in every theme, so it reads as something you can click.
- Only the code block you copied most recently says "Copied". Earlier ones go back to "Copy".
- Clicking + for a new chat no longer leaves an empty saved chat and folder behind.
- Tool-card [show details], file actions and approval buttons are easier to read on light themes.
- The context meter fits its theme and no longer clips when you switch themes.

## Diagnostics

- Exported chat metrics now note when LlamaBoss stopped a reply that was repeating itself, and explain why such replies have no token counts.
