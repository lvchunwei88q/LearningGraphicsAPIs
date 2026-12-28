# `<demo>` — one-line description

> **Template.** Copy this file to `docs/<demo>.md`, keep the section headings and their order exactly
> as they are, and replace every `<...>` placeholder. Write in plain English, present tense, and keep
> the same terms as [graphics-pipeline-notes.md](graphics-pipeline-notes.md). Remove this blockquote
> from the finished page.

What you will see: `<one sentence describing the picture on screen and what moves>`.
Targets: `d3d12_<demo>`, `vulkan_<demo>` — HLSL: `shaders/<demo>.hlsl` — Sources: `source/<demo>/d3d12/`, `source/<demo>/vulkan/`.

## What it shows

- `<API concept 1 — what problem it solves and why the previous demo could not do it>`
- `<API concept 2>`
- `<API concept 3>`

The point of this demo is `<the one idea worth remembering>`; everything else is in service of it.

## How to run

```powershell
.\out\debug\bin\d3d12_<demo>.exe --frames 120
.\out\debug\bin\vulkan_<demo>.exe --frames 120
```

- Expected on screen: `<what the two windows look like, including the animation and its speed>`.
- Controls: `ESC` or close the window to exit; `--frames N` exits automatically after N frames
  (`0` = run until closed).
- Exit code `0` on success; a failure prints `[ERROR] ...` to stdout and returns `1`.
- Requirements: `<anything demo-specific, otherwise write "none beyond the repository README">`.

## Key D3D12 steps

1. `CreateCommittedResource` — `<what resource, which heap type, which initial state>`.
2. `<CreateRenderTargetView / CreateDepthStencilView / CreateShaderResourceView ...>` — `<what it describes>`.
3. `<command list calls in recording order>` — `<why this order/time>`
4. `<barriers>` — `<from state → to state, and which pass needs it>`.
5. `<cleanup>` — `<what must be released before the device>`.

## Key Vulkan steps

1. `vkCreateImage` / `vkCreateBuffer` — `<format, usage flags, memory type>`.
2. `vkCreateImageView` / `vkCreateSampler` — `<aspect, format, sampler state>`.
3. `<render pass / pipeline layout / descriptor set changes>` — `<what was added to the existing setup>`.
4. `<command buffer calls in recording order>` — `<layout transitions, vkCmd... sequence>`.
5. `<cleanup order>` — `<why this order (dependencies between objects)>`.

## D3D12 ↔ Vulkan mapping table

| Step | D3D12 | Vulkan |
| --- | --- | --- |
| `<step name>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |
| `<step name>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |
| `<step name>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |

Add rows for every new object or state this demo introduces; names must match the code exactly.

## Things that bite

- **`<pitfall title>`** — `<what happens if you get it wrong, and the correct setting>`.
  `<symptom you would see on screen or in the validation layer>`.
- **`<pitfall title>`** — `<...>`.
- **`<pitfall title>`** — `<...>`.

Rules for this section:

- Only list pitfalls that were actually met (or are unavoidable) in this demo — not generic advice.
- For each one, state the symptom first (what the picture or log looks like), then the cause, then the fix.
- If a pitfall is a known false positive of the validation layers, say so and mention that it is on the
  shared whitelist instead of presenting it as a bug.

## Verification

| Check | D3D12 | Vulkan |
| --- | --- | --- |
| Build (`build.bat clean`) | `<PASS/FAIL + note>` | `<PASS/FAIL + note>` |
| `--frames 120` exit code | `<0 / other>` | `<0 / other>` |
| `[ERROR]` lines in stdout | `<0>` | `<0>` |
| `[WARN]` / validation lines | `<count + explanation>` | `<count + explanation>` |
| Last log line | `Rendered 120 frames in total` | `<exact expected text>` |
| Screenshot comparison (`99.5%` of pixels with `ΔRGB ≤ 8`) | `<PASS/FAIL + % differing>` | `<PASS/FAIL + % differing>` |

Result: `<one-line conclusion, e.g. "PASS — both backends produce the same image within the pixel threshold.">`
Tooling: `scripts/verify.ps1` runs the whole table; the baseline for all demos lives in
[verification.md](verification.md).

---

### Checklist before committing this page

- [ ] Headings are exactly: What it shows / How to run / Key D3D12 steps / Key Vulkan steps /
      D3D12 ↔ Vulkan mapping table / Things that bite / Verification.
- [ ] The demo name matches the directory `source/<demo>/`, the shader `shaders/<demo>.hlsl`, and the
      targets `d3d12_<demo>` / `vulkan_<demo>`.
- [ ] Every API name in the page appears verbatim in the source.
- [ ] The verification numbers are copied from a real run, not estimated.
- [ ] `docs/learning-path.md` links to this page and no longer marks the demo as pending.