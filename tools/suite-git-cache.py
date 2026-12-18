"""Resolve pinned Git sources for the IGT and Vulkan CTS kit builders.

Both builders load this sibling with runpy under python3 -I. Each parses its
own lock file and extracts sources from the returned bare repository.
"""

import os
import subprocess
from pathlib import Path


def git_env(tmp_dir: Path) -> dict:
    """Keep Git and patch work isolated while honoring host proxy and CA settings."""
    env = {
        'PATH': '/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin',
        'HOME': str(tmp_dir),
        'TMPDIR': str(tmp_dir),
        'GIT_TERMINAL_PROMPT': '0',
        'LC_ALL': 'C',
    }
    for k, v in os.environ.items():
        if k.upper() in ('HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY', 'SSL_CERT_FILE', 'GIT_SSL_CAINFO'):
            env[k] = v
    return env


def _verify_tree(repo: Path, spec: dict, env: dict, description: str):
    tree = subprocess.check_output(
        ['git', '--git-dir', str(repo), 'rev-parse', spec['commit'] + '^{tree}'],
        env=env, text=True,
    ).strip()
    if tree != spec['tree']:
        raise SystemExit(f'{description} tree {tree} != {spec["tree"]}')


def resolve_git_cache(root: Path, name: str, spec: dict, tmp_dir: Path, offline: bool = False,
                      *, extra_caches=(), verbose_errors: bool = False) -> Path:
    """Return a verified bare repository, fetching on a miss unless offline.

    A tree mismatch stops the build even if another cache has the commit.
    IGT diagnostics include the commit on mismatches and the path on misses.
    """
    # Worktrees link to the main checkout's cache for reads only.
    shared_cache = root / 'build/src-cache'
    write_cache = (root / 'build/local-src-cache') if shared_cache.is_symlink() else shared_cache
    env = git_env(tmp_dir)
    detail = f' commit {spec["commit"]}' if verbose_errors else ''

    for candidate_dir in (shared_cache, write_cache, *extra_caches):
        repo = candidate_dir / f'{name}.git'
        if (repo / 'HEAD').exists():
            chk = subprocess.run(
                ['git', '--git-dir', str(repo), 'cat-file', '-e', spec['commit'] + '^{commit}'],
                env=env, capture_output=True,
            )
            if chk.returncode == 0:
                _verify_tree(repo, spec, env, f'{name}: cached{detail}')
                return repo.resolve()

    if offline:
        location = shared_cache if verbose_errors else 'cache'
        raise SystemExit(f'{name} ({spec["commit"]}) missing from {location} and --offline is set')

    write_cache.mkdir(parents=True, exist_ok=True)
    repo = (write_cache / f'{name}.git').resolve()
    if not (repo / 'HEAD').exists():
        subprocess.run(['git', 'init', '--bare', '--quiet', str(repo)], env=env, check=True)
    ssl_args = ['-c', 'http.sslCAInfo=/etc/ssl/cert.pem'] if Path('/etc/ssl/cert.pem').exists() else []
    subprocess.run(
        ['git', *ssl_args, '--git-dir', str(repo), 'fetch', '--quiet', '--no-tags', spec['url'], spec['commit']],
        env=env, check=True,
    )
    _verify_tree(repo, spec, env, f'{name}: fetched{detail}')
    return repo
