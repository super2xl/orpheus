# Orpheus Workflows — reverse-engineering with Claude

Orpheus turns reverse engineering into a conversation. You describe what you want in
plain English; Claude drives Orpheus's 50+ tools over MCP to find it. This is the
cookbook of real, end-to-end workflows.

> New here? Tell your AI client: **"Call `getting_started`, then help me reverse this."**
> The `getting_started` tool hands Claude the whole workflow so it uses the tools in order.

The golden path is always the same: **Orient → Locate → Understand → Verify → (Act)**.

---

## Quickstart — your first 5 minutes

1. Launch Orpheus, click **Connect DMA** (or point it at a target).
2. In Settings → MCP Clients → **Detect Clients** to auto-configure Claude Desktop / Claude Code / Cursor.
3. In your AI client, say:
   > "Use Orpheus. Call getting_started, list the processes, then find the running game and show its modules."
4. Watch Claude call `getting_started → get_processes → get_modules`. You're reversing.

---

## Recipe 1 — Find a value that changes (health, ammo, score, currency)

The classic "find my health address" task. Dynamic values move each run, so you find them
by **what changed**, not a fixed address.

> **You:** "Find the player's health in this game. It's 100 right now."

What Claude does:
1. `get_processes` → the game's pid; `get_modules(pid)` → base addresses.
2. `memory_snapshot` (baseline).
3. **You take damage in-game** (health → e.g. 80).
4. `memory_snapshot` again → `memory_diff` → the handful of addresses that changed from 100→80.
5. Repeat the change-and-diff once or twice to narrow to the one true address.
6. `read_memory` to confirm it tracks health live.
7. `resolve_pointer` / `evaluate_expression` to turn it into a stable **pointer chain**
   (`[[module+0x…]+0x…]`) so it survives a restart.
8. *(optional, Write permission)* `write_memory` to set it.

**Why Orpheus:** snapshot/diff reads straight from the device, so you don't chase stale
cache, and Claude narrows the candidates for you instead of you eyeballing CheatEngine lists.

---

## Recipe 2 — Find the code behind a value or feature

You have an address (from Recipe 1) or a visible string, and you want the function that uses it.

> **You:** "What code writes to this health address?" — or — "Find the function behind the 'Game Over' text."

What Claude does:
1. For a string: `scan_strings` ("Game Over") → its address. For an address: use it directly.
2. `find_xrefs` to that address → the instructions that reference it.
3. `get_function_at` / `find_function_bounds` → the enclosing function.
4. `decompile` → readable pseudocode; `disassemble` / `build_cfg` for the detail.
5. `bookmark_add` the function so you can come back to it.

---

## Recipe 3 — Understand a C++ object (classes, vtables)

Modern games/apps are C++. RTTI recovers real class names and virtual tables.

> **You:** "This pointer is some game object — what class is it and what can it do?"

What Claude does:
1. `rtti_parse_vtable` on the object's vtable pointer → the class name and its virtual methods.
2. `rtti_scan_module` to map many classes in the module at once.
3. `disassemble` / `decompile` a virtual method to see what it does.
4. `read_memory` at field offsets to read the object's members.

---

## Recipe 4 — Make a finding survive the next update

Absolute addresses break when the target updates. Signatures don't.

> **You:** "Turn this function into a signature I can reuse after the game patches."

What Claude does:
1. `generate_signature` at the function → an IDA-style pattern with wildcards over volatile bytes.
2. After an update: `scan_pattern` with that signature → the function's new address. Done.

**Rule of thumb:** save **signatures and pointer chains**, not raw addresses.

---

## Recipe 5 — Test a function safely with the emulator

Run a function in an isolated CPU without touching the live target.

> **You:** "What does this function return for input 0x10?"

What Claude does:
1. `emu_create` → a Unicorn x64 context; `emu_map_module` to bring in the code.
2. `emu_set_registers` (args) → `emu_run` from the function start.
3. `emu_get_registers` → the result. No risk to the target.

---

## Tips that save hours

- **Static vs dynamic:** fixed bytes → `scan_pattern`; a value that changes → snapshot + `memory_diff`.
- **From value to code:** `find_xrefs`. **From code to meaning:** `decompile`. **From object to layout:** `rtti_*`.
- **Stale session?** If every per-process tool errors, `disconnect_dma` then `connect_dma`.
- **Permissions:** read/scan/analyze are on by default; enable **write** and **emulation** in Settings only when you mean to.
- **Let Claude narrow:** describe the goal and the observable change; Orpheus + Claude do the candidate-elimination you'd otherwise do by hand.

---

## No DMA hardware? Analyze a memory dump

Orpheus reads **full physical memory dumps** too (raw, DumpIt, VMware `.vmem`, crash dumps —
not user-mode process minidumps). Every workflow above works the same, minus live writes.

- **Fastest — Try Demo:** click **Try a demo — no hardware** in the sidebar. Orpheus downloads a
  real Windows 10 x64 memory image, verifies it, unzips it, and connects — a one-time ~1.7 GB
  fetch (cached after), then you're reversing real memory with zero hardware.
- **Desktop app:** paste the dump's path into **Load memory dump** in the sidebar.
- **From your AI client:** call `connect_dma` with the path as the device, e.g.
  `connect_dma({ "device_type": "C:/captures/target.raw" })`, then `get_processes`.

Great for CTF memory images, malware triage, and trying Orpheus before you own a DMA rig.
