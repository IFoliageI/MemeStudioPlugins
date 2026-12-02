# MemeStudio Universal Skill API Reference

Transport: Windows Named Pipe `\\.\pipe\MemeStudio.UniversalSkill.v1` (UTF-8 newline-delimited JSON).
Override pipe path via environment variable `MEMESTUDIO_SKILL_PIPE`.

## Request Envelope

```json
{
  "operation": "status | inspect | models | replace | draw | retouch",
  "arguments": {}
}
```

## Response Envelope

Success:
```json
{ "ok": true, "result": { ... } }
```

Failure:
```json
{ "ok": false, "error": "Human-readable error message" }
```

## Operations

### 1. `status`
Returns `{ plugin_id, running, pipe_name, policy, used_today, utc_date }`.

### 2. `inspect`
- `path` (string, required): Absolute local file path of PNG/JPG/WebP/GIF.
- Returns `{ width, height, frames, animated, format }`.

### 3. `models`
- Requires `allow_models = true` in plugin settings.
- Returns `{ models: string[] }`.

### 4. `replace`
- Requires `allow_replace = true` and `confirmed: true`.
- `source` (string, required): Source meme image or GIF path.
- `character` (string, required): Target character reference image path.
- `instruction` (string, optional): Extra editing instruction.
- `count` (int, optional, 1..10, default 1): Number of output copies.
- `max_frames` (int, optional, 0..600): Frame cap for animated GIFs.
- `styles` (string[], optional): Up to 8 style reference image paths.
- `output_parent` (string, optional): Parent directory for isolated output folder.
- `model` (string, optional): Override model name (requires `allow_switch_model = true`).

### 5. `draw`
- Requires `allow_draw = true` and `confirmed: true`.
- `prompt` (string, required): Generation prompt.
- `size` (string, optional, e.g. `"1024x1024"`, `"512x512"`, `"auto"`).
- `quality` (string, optional).
- `count` (int, optional, 1..10, default 1).
- `styles` (string[], optional): Style reference image paths.
- `output_parent` (string, optional).
- `model` (string, optional).

### 6. `retouch`
- Requires `allow_retouch = true` and `confirmed: true`.
- `source` (string, required): Input image or GIF path.
- `instruction` (string, required): Retouching instruction.
- `mode` (string, optional): `"prompt"` (default) or `"region"`.
- `region` (object, optional when `mode == "region"`): `{ x, y, width, height }` normalized in `[0, 1]`.
- `count` (int, optional, 1..10, default 1).
- `output_parent` (string, optional).
- `model` (string, optional).
