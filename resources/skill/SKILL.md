---
name: memestudio
description: Invoke local MemeStudio image generation, character replacement, image retouching, metadata inspection, and model discovery via its Universal Skill bridge. Use when the user asks to inspect images/GIFs, generate stickers/memes, replace characters, or retouch images using MemeStudio.
---

# MemeStudio Universal Skill

This skill connects to a running **MemeStudio** instance on Windows through the current-user SDDL-protected named pipe `\\.\pipe\MemeStudio.UniversalSkill.v1`.

## Prerequisites

1. **MemeStudio** is running with the **通用 Skill 调用 (`memestudio.universal-skill`)** plugin enabled.
2. The required operations (e.g., `inspect`, `models`, `draw`, `replace`, `retouch`) are authorized in MemeStudio's **通用 Skill…** panel.
3. Node.js 18+ is available on `PATH`.

## How to Invoke

Run the bundled zero-dependency bridge script from this skill directory:

```bash
node scripts/memestudio-skill.mjs <operation> '[json_arguments]'
```

### Supported Operations

- **Check service status, permissions & daily quota**:
  ```bash
  node scripts/memestudio-skill.mjs status '{}'
  ```
- **Inspect image or animated GIF metadata (dimensions, frame count, animated flag)**:
  ```bash
  node scripts/memestudio-skill.mjs inspect '{"path":"C:\\path\\to\\image.gif"}'
  ```
- **List available image models from the active endpoint**:
  ```bash
  node scripts/memestudio-skill.mjs models '{}'
  ```
- **Generate an image from a text prompt** (requires `confirmed: true`):
  ```bash
  node scripts/memestudio-skill.mjs draw '{"prompt":"cute chibi cat sticker, white background","size":"1024x1024","count":1,"confirmed":true}'
  ```
- **Replace the main character in a static image or GIF** (requires `confirmed: true`):
  ```bash
  node scripts/memestudio-skill.mjs replace '{"source":"C:\\in\\meme.png","character":"C:\\in\\char.png","instruction":"keep expression","count":1,"confirmed":true}'
  ```
- **Retouch an image by prompt or localized region** (requires `confirmed: true`):
  ```bash
  node scripts/memestudio-skill.mjs retouch '{"source":"C:\\in\\meme.png","instruction":"change scarf to blue","mode":"prompt","count":1,"confirmed":true}'
  ```

For full argument schemas, optional fields, and error handling, read `references/api.md`.
