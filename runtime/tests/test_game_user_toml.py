#!/usr/bin/env python3
"""The player's discs under RecompLauncher: {data}/game.user.toml.

tools/game_user_toml.py renders the file update_disc_set.py writes and layers
it over a parsed game.toml for the CLI (psxrecomp_cli.load_sections). Checked:

  without RECOMPLAUNCHER_DATA the shipped sections come back unchanged;
  a one-disc user file replaces the shipped discs and serials;
  a set replaces disc, discs and disc_serials, and required_disc_fps only
      when the shipped file has a [netplay] section;
  a user file that names no disc leaves the shipped discs alone;
  load_sections reads the layer.
"""
from __future__ import annotations

import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools"))

import psxrecomp_cli  # noqa: E402
from game_user_toml import apply_user_layer, render_user_toml  # noqa: E402

SHIPPED = """[game]
name = "Test"
exe = "disc/SLES_000.01"
discs = [
    "disc/one.cue",
    "disc/two.cue",
]
disc_serials = ["SLES-00001", "SLES-00002"]

[netplay]
required_disc_fps = ["aa", "bb"]
"""


def parse(text: str):
    return psxrecomp_cli.parse_toml_simple(text)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="game_user_toml_") as tmp:
        data = Path(tmp) / "data"
        data.mkdir()
        user = data / "game.user.toml"
        os.environ.pop("RECOMPLAUNCHER_DATA", None)

        secs = apply_user_layer(parse(SHIPPED), parse)
        assert secs["game"]["discs"] == ["disc/one.cue", "disc/two.cue"], secs["game"]

        os.environ["RECOMPLAUNCHER_DATA"] = str(data)
        secs = apply_user_layer(parse(SHIPPED), parse)
        assert secs["game"]["discs"] == ["disc/one.cue", "disc/two.cue"], "no user file"

        one = "C:\\Games\\one.cue" if os.name == "nt" else "/games/one.cue"
        user.write_text(render_user_toml([one], ["SLES-00001"], [""], netplay=True),
                        encoding="utf-8")
        secs = apply_user_layer(parse(SHIPPED), parse)
        game = secs["game"]
        assert Path(game.get("disc", "")) == Path(one), game
        assert "discs" not in game and "disc_serials" not in game, game
        assert secs["netplay"]["required_disc_fps"] == ["aa", "bb"], secs["netplay"]
        assert game["exe"] == "disc/SLES_000.01", game

        user.write_text(render_user_toml(["/g/1.cue", "/g/2.cue"], ["S-1", "S-2"],
                                         ["cc", "dd"], netplay=True), encoding="utf-8")
        secs = apply_user_layer(parse(SHIPPED), parse)
        assert secs["game"]["discs"] == ["/g/1.cue", "/g/2.cue"], secs["game"]
        assert secs["game"]["disc_serials"] == ["S-1", "S-2"], secs["game"]
        assert secs["netplay"]["required_disc_fps"] == ["cc", "dd"], secs["netplay"]

        no_net = SHIPPED.split("[netplay]")[0]
        secs = apply_user_layer(parse(no_net), parse)
        assert "netplay" not in secs or "required_disc_fps" not in secs["netplay"], secs

        user.write_text("[game]\nname = \"ignored\"\n", encoding="utf-8")
        secs = apply_user_layer(parse(SHIPPED), parse)
        assert secs["game"]["discs"] == ["disc/one.cue", "disc/two.cue"], secs["game"]
        assert secs["game"]["name"] == "Test", secs["game"]

        user.write_text(render_user_toml(["/g/a.cue"], [""], [""], netplay=False),
                        encoding="utf-8")
        shipped = Path(tmp) / "game.toml"
        shipped.write_text(SHIPPED, encoding="utf-8")
        assert psxrecomp_cli.load_sections(shipped)["game"]["disc"] == "/g/a.cue"
    print("game_user_toml: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
