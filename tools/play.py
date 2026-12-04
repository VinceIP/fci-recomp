"""Start one of the release's games (the start step in recomplauncher.json): play.py fci | evo.
Starts the title's executable from its install folder and ends with the game's exit code."""

from pathlib import Path
import subprocess
import sys

import titles

# the game ids of recomplauncher.json's games, by title
GAMES = {"fci": "instincts", "evo": "evolution"}


def exe_for(name):
    """the game's executable: the release folder's (this tools/ folder's parent) <title folder>"""
    title = titles.TITLES[GAMES[name]]
    return Path(__file__).resolve().parent.parent / title.folder / title.game_exe


def main(argv):
    if len(argv) != 2 or argv[1] not in GAMES:
        print(f"usage: play.py {' | '.join(GAMES)}", file=sys.stderr)
        return 2
    exe = exe_for(argv[1])
    if not exe.exists():
        print(f"error: {exe.name} is not built yet; run the setup step first", file=sys.stderr)
        return 2
    return subprocess.call([str(exe)], cwd=exe.parent)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
