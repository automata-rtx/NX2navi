from pathlib import Path
import importlib.util

OUT = Path(__file__).resolve().parent
PROVEN = OUT.parent / "resource-core-hybrid-05-on-06" / "build_candidate.py"


def main():
    recipe = importlib.util.spec_from_file_location("working_placement_lineage", PROVEN)
    build = importlib.util.module_from_spec(recipe)
    recipe.loader.exec_module(build)
    build.OUT = OUT
    build.BASELINE = OUT / "baseline"
    argv = __import__("sys").argv
    argv[1:] = ["--preflight"]
    build.main()


if __name__ == "__main__":
    main()
