"""Build identities: not kept here.

The port's test records key results by what a build was made from. This repository has no test records, so there is
nothing to register, and no earlier build is ever claimed to be current: tools/port/build.py's own Ninja graph decides
what to rebuild.
"""
from __future__ import annotations

from pathlib import Path


def register(rec: dict) -> dict | None:
    return None


def current(worker: str) -> Path | None:
    return None
