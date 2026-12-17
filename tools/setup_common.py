"""Shared helpers for the dependency vendoring scripts under tools/*-build/.

Not imported by Cerberus's own engine code -- this is setup-time tooling
only, invoked by scripts/Setup.py and by each tools/*-build/setup_*.py
script on its own. Lives one level above the per-dependency directories
specifically so usd-build, libtiff-build and openexr-build share one
implementation of:

- robust_rmtree(): deleting a git checkout on Windows. git marks object
  files read-only after cloning (sometimes the whole working tree), and
  plain shutil.rmtree fails on the first one it hits with
  PermissionError (WinError 5) -- confirmed directly against a real
  setup_libtiff.py run, not a hypothetical (see docs/tasks/done/T16-usd-import.md
  Stage 1 Progress log).
- CheckoutMarker: tracking which pinned tag a scratch git checkout actually
  contains, without re-deriving it from `git describe --tags --exact-match`
  against the checkout. That command turned out to be the wrong tool for
  this: a shallow `--depth 1` clone does not reliably leave a locally
  resolvable tag ref on every git version, and an interrupted/partial
  clone makes the command fail outright -- the failure was caught and
  treated as "wrong version is checked out", which triggered an
  unnecessary re-clone of an already-correct checkout, which then hit the
  read-only-file deletion problem above. A plain marker file this code
  controls entirely cannot misfire the way the git-based check did.

Requires Python 3.9 (matches scripts/Setup.py's own stated minimum,
Python 3.8+) -- deliberately avoids anything newer, e.g. shutil.rmtree's
`onexc` parameter (3.12+) or PEP 604 `X | Y` type hints (3.10+).
"""

import shutil
import stat
from pathlib import Path


def robust_rmtree(path: Path) -> None:
    """Deletes `path` recursively, clearing read-only attributes as needed.

    A no-op if `path` doesn't exist, so callers don't need their own
    existence check first.
    """
    if not path.exists():
        return

    def _clear_readonly_and_retry(func, failed_path, exc_info):
        del exc_info  # Unused -- the retry itself reveals whether this actually fixed it.
        try:
            Path(failed_path).chmod(stat.S_IWRITE)
        except OSError:
            pass
        func(failed_path)

    # `onerror`, not the Python 3.12+ `onexc` -- this has to keep working on
    # Python 3.9. `onerror` is deprecated as of 3.12 but not removed until
    # 3.14, so this stays correct across the whole 3.9-3.13 range.
    shutil.rmtree(path, onerror=_clear_readonly_and_retry)


class CheckoutMarker:
    """One marker file per scratch git checkout, recording the tag it was
    last cloned at. Sits next to the checkout directory (not inside it), so
    deleting the checkout directory never takes the marker down with it,
    and an interrupted clone (which never reaches record()) correctly
    leaves no marker behind for the next run to find.
    """

    def __init__(self, checkout_dir: Path):
        self._path = checkout_dir.parent / (checkout_dir.name + ".tag")

    def matches(self, tag: str) -> bool:
        if not self._path.is_file():
            return False
        return self._path.read_text(encoding="utf-8").strip() == tag

    def record(self, tag: str) -> None:
        self._path.parent.mkdir(parents=True, exist_ok=True)
        self._path.write_text(tag, encoding="utf-8")

    def clear(self) -> None:
        if self._path.exists():
            self._path.unlink()
