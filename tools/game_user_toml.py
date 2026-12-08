"""The player's disc list under RecompLauncher: {data}/game.user.toml.

Every release replaces the shipped game.toml, so under RecompLauncher
(RECOMPLAUNCHER_DATA set) setup does not write the player's discs into it.
They go into game.user.toml in the launcher's data folder, which is layered
over game.toml by every reader (this module for the Python tools,
recompiler/src/config_loader.cpp for the recompiler and the runtime, the setup
host's roster reader):

  [game] disc / discs / disc_serials   replace the shipped ones when the user
                                       file names a disc
  [netplay] required_disc_fps          replaces the shipped list when the
                                       shipped file has a [netplay] section

Nothing else is read from it. Without RECOMPLAUNCHER_DATA nothing changes.

Runs on Python 3.9 (the CLI's floor).
"""
from __future__ import annotations

import os
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

USER_TOML_NAME = "game.user.toml"

Sections = Dict[str, Dict[str, Any]]


def user_toml_path() -> Optional[Path]:
    """{data}/game.user.toml under RecompLauncher, else None."""
    data = os.environ.get("RECOMPLAUNCHER_DATA", "")
    return Path(data) / USER_TOML_NAME if data else None


def apply_user_layer(sections: Sections, parse: Callable[[str], Sections]) -> Sections:
    """*sections* (a parsed game.toml) with the user file's discs over it."""
    path = user_toml_path()
    if path is None or not path.is_file():
        return sections
    layer = parse(path.read_text(encoding="utf-8-sig"))
    lgame = layer.get("game") or {}
    game = sections.get("game")
    if game is not None and ("disc" in lgame or "discs" in lgame):
        for key in ("disc", "discs", "disc_serials"):
            game.pop(key, None)
            if key in lgame:
                game[key] = lgame[key]
    lnet = layer.get("netplay") or {}
    if "netplay" in sections and "required_disc_fps" in lnet:
        sections["netplay"]["required_disc_fps"] = lnet["required_disc_fps"]
    return sections


def _escape(s: str) -> str:
    # Windows paths are written with '/', which Windows takes as well: the
    # CLI's and the setup host's small TOML readers do not undo escapes, so a
    # path without any reads the same in all three readers.
    if os.name == "nt":
        s = s.replace("\\", "/")
    return s.replace("\\", "\\\\").replace('"', '\\"')


def _array(key: str, values: List[str]) -> List[str]:
    return [f"{key} = ["] + [f'    "{_escape(v)}",' for v in values] + ["]"]


def render_user_toml(paths: List[str], serials: List[str], fps: List[str],
                     *, netplay: bool) -> str:
    """The whole user file for these discs (disc 1 first)."""
    lines = [
        "# Your discs for this game, written by setup under RecompLauncher.",
        "# Layered over the shipped game.toml; the next setup replaces it.",
        "[game]",
    ]
    if len(paths) == 1:
        lines.append(f'disc = "{_escape(paths[0])}"')
    else:
        lines += _array("discs", paths)
        if any(serials):
            lines += _array("disc_serials", serials)
    if netplay and len(paths) > 1 and any(fps):
        lines += ["", "[netplay]"] + _array("required_disc_fps", fps)
    return "\n".join(lines) + "\n"
