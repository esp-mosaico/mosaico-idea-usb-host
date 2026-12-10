# Agent Skills

This directory contains open-source [Agent Skills](https://agentskills.io) published alongside this repository so AI coding agents in **other projects** can reuse the modular ESP32-S31 / ESP-Mosaico components (`components/`) and hardware engineering lessons directly.

## Available Skills

| Skill | Path | Purpose |
| --- | --- | --- |
| `esp-mosaico-usb-host-kit` | [`esp-mosaico-usb-host-kit/SKILL.md`](esp-mosaico-usb-host-kit/SKILL.md) | Reusable ESP32-S31 USB Host (HID/XInput/MIDI/UVC/UAC1/MSC), HW JPEG/PPA, Ogg Opus/MP3/WAV, safe `/nand` LittleFS, Vibe Mode preferences, Wi-Fi STA, HW-JPEG Iris screenshots & host RGB565 simulator |

## Install into Another Project (Open Source)

### 1. Universal CLI (`npx skills`)

```bash
npx skills add esp-mosaico/mosaico-idea-usb-host --skill esp-mosaico-usb-host-kit
```

### 2. Project-Level Install (Recommended for Teams via Git)

Copy `skills/esp-mosaico-usb-host-kit` into your target project's agent discovery directory:

```bash
# Antigravity / Codex / Gemini CLI / Agent Skills standard:
mkdir -p /path/to/your-project/.agents/skills
cp -R skills/esp-mosaico-usb-host-kit /path/to/your-project/.agents/skills/

# Claude Code:
mkdir -p /path/to/your-project/.claude/skills
cp -R skills/esp-mosaico-usb-host-kit /path/to/your-project/.claude/skills/
```

### 3. Machine-Global Install (Available Across All Local Projects)

```bash
# Antigravity global skills:
mkdir -p ~/.gemini/config/skills
cp -R skills/esp-mosaico-usb-host-kit ~/.gemini/config/skills/

# Shared ~/.agents/skills (Codex / Claude Code / multi-agent):
mkdir -p ~/.agents/skills
cp -R skills/esp-mosaico-usb-host-kit ~/.agents/skills/
```

## Using the Bundled Component Helper

Once installed (even standalone without cloning this repository), your AI agent or team can run `scripts/export_components.py` to generate `idf_component.yml` Git dependencies, `EXTRA_COMPONENT_DIRS` CMake snippets, or vendor the minimal component closure:

```bash
# Generate ESP-IDF Component Manager (idf_component.yml) Git dependencies:
python3 <skill-dir>/scripts/export_components.py \
  --mode idf-yml \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-host

# Or vendor components directly from Git into your project:
python3 <skill-dir>/scripts/export_components.py \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-platform \
  --target /path/to/your-project
```
