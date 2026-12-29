# Copyright (c) 2025 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

import os
from pathlib import Path

import pytest

# Large, immutable test inputs (released firmware bundles etc.) are not downloaded by
# the tests. CI fetches them into this directory beforehand (see fixtures.txt); tests
# that need one skip if it is not there.
FIXTURES_DIR = Path(os.environ.get("TT_TEST_FIXTURES", "/tmp/fixtures"))


def get_fixture(name: str) -> Path:
    """
    Return the path of a downloaded test input, or skip the test if it is missing.

    The returned file is shared between tests and must be treated as read-only:
    tests that modify it must copy it into their own temporary directory first.
    """
    path = FIXTURES_DIR / name
    if not path.is_file() or path.stat().st_size == 0:
        pytest.skip(f"fixture {name} not found in {FIXTURES_DIR}")
    return path


@pytest.fixture(scope="session")
def fixture_file():
    return get_fixture
