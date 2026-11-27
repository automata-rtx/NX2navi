"""Verified normal-stage publication shared by successive candidate builders."""

import json
from pathlib import Path
import subprocess
import sys


def publish_normal(stage, worktree):
    stage = Path(stage).resolve(strict=True)
    worktree = Path(worktree).resolve(strict=True)
    if stage.parent != worktree / 'build' or not stage.name.startswith('resource-core-hybrid-'):
        raise ValueError('Publication requires a normal candidate stage in this worktree')
    manifest = json.loads((stage / 'input-manifest.json').read_bytes())
    verified = json.loads((stage / 'verified-build.json').read_bytes())
    if manifest.get('diagnostic') or verified.get('diagnostic'):
        return False
    if verified['sha256'] != manifest['sha256'] or Path(verified['exe']).resolve() != stage / 'ocarina.exe':
        raise ValueError('The linked executable and normal verification receipt disagree')
    publisher = worktree / 'tools/publish_latest_build.py'
    subprocess.run([sys.executable, '-B', str(publisher), '--build', str(stage)], cwd=worktree, check=True,
                   creationflags=subprocess.CREATE_NO_WINDOW)
    return True


def wire_normal_builder(recipe):
    """Compose a verified normal recipe with one maintained post-link callback."""
    repository = 'REPO = OUT.parents[1]\n'
    import_hook = 'sys.path.insert(0, str(REPO / "tools"))\nfrom normal_build_postlink import publish_normal\n'
    post_link = '    publish_normal(OUT, REPO)\n'
    recipe = recipe.replace('from publish_normal import publish_normal\n', '')
    if import_hook not in recipe:
        if recipe.count(repository) != 1:
            raise ValueError('Expected one normal recipe worktree anchor')
        recipe = recipe.replace(repository, repository + import_hook)
    if post_link not in recipe:
        receipt = '    write_json(OUT / "checkpoint-verification.json", verified)\n'
        if recipe.count(receipt) != 1:
            raise ValueError('Expected one verified normal checkpoint publication anchor')
        recipe = recipe.replace(receipt, receipt + post_link)
    if recipe.count(import_hook) != 1 or recipe.count(post_link) != 1:
        raise ValueError('Expected one maintained normal post-link callback')
    return recipe


def write_normal_builder(destination, recipe):
    destination.write_text(wire_normal_builder(recipe), encoding='utf-8')
