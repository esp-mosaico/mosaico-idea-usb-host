#!/usr/bin/env python3
"""Reuse modular ESP-Mosaico / ESP32-S31 components in other ESP-IDF projects.

Zero external dependencies (Python 3 stdlib only). Resolves the verified acyclic
component dependency graph and supports three open-source reuse modes:
  - copy    (default): vendor the minimal transitive closure into <target>/components/
  - idf-yml : print ready-to-paste main/idf_component.yml Git dependency entries
  - cmake   : print EXTRA_COMPONENT_DIRS snippet for a git submodule or local clone

Works both inside a cloned repository (auto-detects components/) and standalone
when only the skill directory is installed (pass --source <dir> or --git <url>).
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = Path(__file__).resolve().parent

# Exact acyclic component dependency graph under components/.
COMPONENT_DEPS: dict[str, list[str]] = {
    "app_types": [],
    "app_display": [],
    "app_jpeg": [],
    "app_audio_codec": [],
    "usbh": ["app_types"],
    "app_store": ["app_types"],
    "app_board": ["app_types"],
    "app_net": ["app_types"],
    "app_screen": ["app_jpeg"],
    "app_ui": ["app_types"],
    "app_pics": ["app_jpeg", "app_types", "app_ui", "usbh"],
    "app_cam": ["usbh", "app_jpeg", "app_pics", "app_store", "app_ui"],
    "app_audio": ["app_types", "app_audio_codec", "app_store", "usbh", "app_ui"],
    "app_lib": [
        "app_types",
        "app_store",
        "app_pics",
        "app_jpeg",
        "app_audio_codec",
        "app_audio",
        "usbh",
        "app_ui",
    ],
}

COMPONENT_DESC: dict[str, tuple[str, str]] = {
    "app_types": ("Tier 0", "Shared value types (app_input_t, app_snapshot_t, app_lang_t)"),
    "usbh": ("Tier 1", "ESP32-S31 USB Host (HID/XInput/MIDI/UVC/UAC1/MSC + S31 CMake patches)"),
    "app_audio_codec": ("Tier 1", "Ogg Opus record/play, MP3/WAV decode & file metadata"),
    "app_jpeg": ("Tier 1", "ESP32-S31 HW JPEG decode/encode + PPA scale/mirror + PSRAM alloc"),
    "app_display": ("Tier 1", "CO5300 OLED + touch adapter for esp-gsp"),
    "app_store": ("Tier 1", "Safe /nand SPI-NAND LittleFS mount (coexists with Vibe Mode) + index"),
    "app_board": ("Tier 1", "Vibe Mode sysmeta/vibe_prefs inheritance, haptics, battery, AI/Boot keys"),
    "app_net": ("Tier 1", "Non-blocking Wi-Fi STA (inherits Vibe Mode Wi-Fi), mDNS, SNTP"),
    "app_screen": ("Tier 1", "Callback-driven HW JPEG ESP-Iris screenshot backend"),
    "app_ui": ("Tier 2", "Pure C 480x480 RGB565 UI + app_gfx + host preview simulator"),
    "app_pics": ("Tier 2", "Async PSRAM JPEG LRU cache + PPA fit/crop/mirror helper"),
    "app_cam": ("Tier 2", "UVC stream mailbox/loan worker, MJPEG/YUY2 decode, photo & timelapse"),
    "app_audio": ("Tier 2", "48 kHz mixer (ES8311 + UAC1), synth/drums, YIN tuner, Opus rec, AUI1"),
    "app_lib": ("Tier 2", "NAND library + USB FAT drive browser/text/copy/probe worker"),
}

RECIPES: dict[str, tuple[list[str], str]] = {
    "usb-host": (["usbh"], "USB Host only (HID/XInput/MIDI/UVC/UAC1/MSC), zero UI dependency"),
    "jpeg": (["app_jpeg"], "ESP32-S31 HW JPEG codec + PPA scaler only"),
    "audio-codec": (["app_audio_codec"], "Ogg Opus / MP3 / WAV file codec only"),
    "nand-store": (["app_store"], "Safe /nand SPI-NAND LittleFS coexistence with Vibe Mode"),
    "board": (["app_board"], "Vibe Mode prefs inheritance, haptics, battery, AI & Boot keys"),
    "wifi": (["app_net"], "Non-blocking Wi-Fi STA + Vibe Mode credential inheritance + SNTP/mDNS"),
    "screen": (["app_screen"], "Callback-based HW JPEG ESP-Iris screenshots (includes app_jpeg)"),
    "display": (["app_display"], "CO5300 OLED + touch GSP display adapter"),
    "platform": (
        ["app_store", "app_board", "app_net", "app_screen", "app_display"],
        "All zero-UI ESP-Mosaico platform services (storage + board + Wi-Fi + screen + display)",
    ),
    "usb-platform": (
        ["usbh", "app_store", "app_board", "app_net", "app_screen", "app_audio_codec", "app_display"],
        "All Tier 0 + Tier 1 UI-free components (full hardware/USB/codec/platform stack)",
    ),
    "all": (list(COMPONENT_DEPS.keys()), "All 14 modular components (including app_ui & media pipelines)"),
}

SDKCONFIG_BLOCKS: dict[str, tuple[str, list[str]]] = {
    "psram": (
        "PSRAM & external-memory stacks (needed by usbh, app_jpeg, app_pics, app_cam, app_audio, app_lib, app_screen)",
        [
            "CONFIG_SPIRAM=y",
            "CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y",
            "CONFIG_FREERTOS_SUPPORT_STATIC_ALLOCATION=y",
            "CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y",
        ],
    ),
    "usbh": (
        "ESP32-S31 USB Host + FATFS (required by usbh)",
        [
            "CONFIG_FREERTOS_HZ=1000",
            "CONFIG_USB_HOST_HUBS_SUPPORTED=y",
            "CONFIG_USB_HOST_HUB_MULTI_LEVEL=y",
            "CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=4096",
            "CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED=y",
            "CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y",
            "CONFIG_UVC_CHECK_PAYLOAD_HEADER_EOH=n",
            "CONFIG_UVC_CHECK_PAYLOAD_HEADER_ERR=n",
            "CONFIG_FATFS_LFN_HEAP=y",
            "CONFIG_FATFS_MAX_LFN=255",
            "CONFIG_FATFS_API_ENCODING_UTF_8=y",
            "CONFIG_FATFS_CODEPAGE_936=y",
            "# Keep UART0 Iris + auto-accept when USB-C is owned by USB Host:",
            "# CONFIG_ESP_IRIS_TRANSPORT_USB is not set",
            "# CONFIG_ESP_IRIS_TRANSPORT_USB_SERIAL_JTAG is not set",
            "CONFIG_ESP_IRIS_TRANSPORT_UART=y",
            "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
            "CONFIG_FACTORY_RECOVERY_BOOT_GPIO=7",
        ],
    ),
    "app_store": (
        "SPI-NAND LittleFS (required by app_store)",
        [
            "CONFIG_NAND_FLASH_ENABLE_BDL=y",
            "CONFIG_LITTLEFS_OBJ_NAME_LEN=255",
            "CONFIG_LITTLEFS_CACHE_SIZE=4096",
            "CONFIG_LITTLEFS_LOOKAHEAD_SIZE=8192",
            "CONFIG_LITTLEFS_MALLOC_STRATEGY_SPIRAM=y",
        ],
    ),
    "app_net": (
        "Wi-Fi station RAM-light config (recommended by app_net)",
        [
            "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y",
            "CONFIG_ESP_WIFI_NVS_ENABLED=n",
            "CONFIG_ESP_WIFI_STA_DISCONNECTED_PM_ENABLE=n",
            "CONFIG_LWIP_SNTP_MAX_SERVERS=2",
        ],
    ),
    "app_display": (
        "CO5300 TE sync (recommended by app_display)",
        [
            "CONFIG_BSP_CO5300_ENABLE_TE=y",
        ],
    ),
    "app_audio": (
        "Board ES8311 codec (required by app_audio)",
        [
            "CONFIG_CODEC_ES8311_SUPPORT=y",
        ],
    ),
}

NEEDS_PSRAM = {"usbh", "app_jpeg", "app_pics", "app_cam", "app_audio", "app_lib", "app_screen"}


def detect_default_source() -> Path | None:
    env = os.environ.get("ESP_MOSAICO_USB_HOST_ROOT")
    if env:
        p = Path(env).expanduser().resolve()
        cand = p / "components" if (p / "components").is_dir() else p
        if (cand / "app_types" / "CMakeLists.txt").is_file():
            return cand
    # Walk up from script dir (supports skills/<name>/scripts/ and .agents/skills/<name>/scripts/)
    for parent in SCRIPT_DIR.parents:
        cand = parent / "components"
        if (cand / "app_types" / "CMakeLists.txt").is_file():
            return cand
    return None


def resolve_closure(roots: list[str]) -> list[str]:
    ordered: list[str] = []
    visiting: set[str] = set()
    visited: set[str] = set()

    def dfs(name: str) -> None:
        if name not in COMPONENT_DEPS:
            raise SystemExit(f"Unknown component: {name!r}. Run with --list to see valid names.")
        if name in visited:
            return
        if name in visiting:
            raise SystemExit(f"Cycle detected involving {name!r}")
        visiting.add(name)
        for dep in COMPONENT_DEPS[name]:
            dfs(dep)
        visiting.remove(name)
        visited.add(name)
        ordered.append(name)

    for root in roots:
        dfs(root)
    return ordered


def copy_component(src: Path, dst: Path, *, include_tests: bool) -> int:
    def ignore(directory: str, entries: list[str]) -> set[str]:
        skip = {"__pycache__", ".DS_Store"}
        rel = Path(directory).relative_to(src)
        for item in entries:
            if item.endswith(".pyc") or item.startswith("build-"):
                skip.add(item)
            if not include_tests and rel == Path(".") and item == "tests":
                skip.add(item)
        return skip

    shutil.copytree(src, dst, ignore=ignore)
    return sum(1 for p in dst.rglob("*") if p.is_file())


def print_list() -> None:
    print("Components (acyclic DAG):")
    for name, deps in COMPONENT_DEPS.items():
        tier, desc = COMPONENT_DESC[name]
        dep_str = f"  deps=[{', '.join(deps)}]" if deps else ""
        print(f"  {name:<18} ({tier}) {desc}{dep_str}")
    print("\nNamed recipes (--recipe <name>):")
    for name, (roots, desc) in RECIPES.items():
        closure = resolve_closure(roots)
        print(f"  {name:<14} -> {', '.join(closure)}")
        print(f"                    {desc}")


def print_integration_guide(selected: list[str], roots: list[str]) -> None:
    print("\n--- CMake snippet (in your app's main/CMakeLists.txt) ---")
    print(f"PRIV_REQUIRES {' '.join(roots)}")
    if set(selected) != set(roots):
        print(f"# Transitive components also required: {', '.join(c for c in selected if c not in roots)}")

    blocks: list[str] = []
    if set(selected) & NEEDS_PSRAM:
        blocks.append("psram")
    for key in ("usbh", "app_store", "app_net", "app_display", "app_audio"):
        if key in selected:
            blocks.append(key)
    if blocks:
        print("\n--- Recommended sdkconfig.defaults additions ---")
        for key in blocks:
            title, lines = SDKCONFIG_BLOCKS[key]
            print(f"# {title}")
            for line in lines:
                print(line)
            print()


def print_idf_yml(selected: list[str], git_url: str, ref: str | None) -> None:
    print("--- Paste into your app's main/idf_component.yml ---")
    print("dependencies:")
    for comp in selected:
        print(f"  {comp}:")
        print(f"    git: {git_url}")
        print(f"    path: components/{comp}")
        if ref:
            print(f"    version: \"{ref}\"")


def print_cmake_dirs(selected: list[str], prefix: str) -> None:
    clean_prefix = prefix.rstrip("/")
    print("--- Paste into your project root CMakeLists.txt ---")
    print("list(APPEND EXTRA_COMPONENT_DIRS")
    for comp in selected:
        print(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{clean_prefix}/components/{comp}"')
    print(")")


def clone_remote(git_url: str, ref: str | None, dest: Path) -> Path:
    if ref:
        dest.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "init", "-q", str(dest)], check=True)
        subprocess.run(["git", "-C", str(dest), "remote", "add", "origin", git_url], check=True)
        subprocess.run(["git", "-C", str(dest), "fetch", "--depth", "1", "origin", ref], check=True)
        subprocess.run(["git", "-C", str(dest), "checkout", "-q", "FETCH_HEAD"], check=True)
    else:
        subprocess.run(["git", "clone", "--depth", "1", git_url, str(dest)], check=True)
    comp_dir = dest / "components"
    if not comp_dir.is_dir():
        raise SystemExit(f"Cloned repository does not contain components/: {git_url}")
    return comp_dir


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--list", action="store_true", help="List all components and recipes")
    parser.add_argument(
        "--mode",
        choices=("copy", "idf-yml", "cmake"),
        default="copy",
        help="Output mode: copy components (default), generate idf_component.yml, or print EXTRA_COMPONENT_DIRS",
    )
    parser.add_argument("--recipe", choices=sorted(RECIPES), help="Select a named component recipe")
    parser.add_argument("--components", nargs="+", help="Explicit component names to select")
    parser.add_argument("--target", type=Path, help="Target ESP-IDF project root (for --mode copy)")
    parser.add_argument("--source", type=Path, help="Local repo root or components/ directory")
    parser.add_argument("--git", dest="git_url", help="Public Git repository URL (for --mode idf-yml or remote --mode copy)")
    parser.add_argument("--ref", help="Optional Git branch/tag/commit for --git")
    parser.add_argument("--prefix", default="deps/usb-host", help="Submodule relative path (for --mode cmake)")
    parser.add_argument("--no-tests", action="store_true", help="Omit component tests/ directories when copying")
    parser.add_argument("--force", action="store_true", help="Overwrite existing target component directories")
    parser.add_argument("--dry-run", action="store_true", help="Show resolved closure and snippets without writing files")
    args = parser.parse_args()

    if args.list:
        print_list()
        return 0

    roots: list[str] = []
    if args.recipe:
        roots.extend(RECIPES[args.recipe][0])
    if args.components:
        roots.extend(args.components)
    if not roots:
        parser.error("Provide --list, --recipe, or --components")

    roots = list(dict.fromkeys(roots))
    closure = resolve_closure(roots)
    print(f"Resolved {len(closure)} component(s) in topological order: {', '.join(closure)}\n")

    if args.mode == "idf-yml":
        git_url = args.git_url or "https://github.com/esp-mosaico/mosaico-idea-usb-host.git"
        print_idf_yml(closure, git_url, args.ref)
        print_integration_guide(closure, roots)
        return 0

    if args.mode == "cmake":
        print_cmake_dirs(closure, args.prefix)
        print_integration_guide(closure, roots)
        return 0

    # --mode copy
    if args.dry_run:
        if args.target:
            print(f"[dry-run] Would copy into: {(args.target.resolve() / 'components')}")
        print_integration_guide(closure, roots)
        return 0

    if not args.target:
        parser.error("--target <project_dir> is required for --mode copy unless --dry-run is set")

    dst_components = args.target.resolve() / "components"
    collisions = [c for c in closure if (dst_components / c).exists()]
    if collisions and not args.force:
        raise SystemExit(
            f"Target already has component(s): {', '.join(collisions)} in {dst_components}. "
            "Pass --force to overwrite."
        )

    tmp_ctx = None
    try:
        if args.source:
            p = args.source.expanduser().resolve()
            src_root = p / "components" if (p / "components").is_dir() else p
        elif args.git_url:
            tmp_ctx = tempfile.TemporaryDirectory(prefix="mosaico-usb-host-")
            src_root = clone_remote(args.git_url, args.ref, Path(tmp_ctx.name) / "repo")
        else:
            detected = detect_default_source()
            if not detected:
                raise SystemExit(
                    "Could not locate local components/. Pass --source <repo_or_components_dir>, "
                    "--git <repo_url>, or set ESP_MOSAICO_USB_HOST_ROOT."
                )
            src_root = detected

        for comp in closure:
            src_comp = (src_root / comp).resolve()
            dst_comp = (dst_components / comp).resolve()
            if not (src_comp / "CMakeLists.txt").is_file():
                raise SystemExit(f"Missing component in source: {src_comp}")
            if src_comp == dst_comp or src_comp in dst_comp.parents or dst_comp in src_comp.parents:
                raise SystemExit(f"Refusing to overwrite overlapping source/target component directory: {dst_comp}")

        dst_components.mkdir(parents=True, exist_ok=True)
        total_files = 0
        for comp in closure:
            dst = dst_components / comp
            if dst.exists():
                shutil.rmtree(dst)
            count = copy_component(src_root / comp, dst, include_tests=not args.no_tests)
            total_files += count
            print(f"  copied {comp:<18} ({count} files) -> {dst}")

        print(f"\nExported {len(closure)} components ({total_files} files) into {dst_components}")
        print_integration_guide(closure, roots)
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()
    return 0


if __name__ == "__main__":
    sys.exit(main())
