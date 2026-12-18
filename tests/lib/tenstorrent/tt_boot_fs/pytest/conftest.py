# Copyright (c) 2025 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

import logging
import os
from pathlib import Path

import pytest
import requests

logger = logging.getLogger(__name__)

# Tests that download release assets from GitHub are flaky in CI (slow or stalled
# downloads), so they are skipped unless explicitly enabled.
RUN_NETWORK_TESTS = os.environ.get("TT_RUN_NETWORK_TESTS") == "1"


@pytest.fixture(scope="session")
def fwbundle_cache(tmp_path_factory: pytest.TempPathFactory):
    """
    Download each firmware bundle at most once per pytest session.

    Returns a callable ``get(url) -> Path``. The returned file is shared between
    tests and must be treated as read-only: tests that modify a bundle must copy
    it into their own temporary directory first.
    """
    if not RUN_NETWORK_TESTS:
        pytest.skip("network test; set TT_RUN_NETWORK_TESTS=1 to run")
    cache_dir = tmp_path_factory.mktemp("fwbundles")

    def get(url: str) -> Path:
        dest = cache_dir / Path(url).name
        if not dest.exists():
            logger.info(f"Downloading firmware bundle from {url} to {dest}")
            response = requests.get(url, timeout=60)
            response.raise_for_status()
            # Write atomically so a failed download never leaves a partial file
            partial = dest.with_suffix(dest.suffix + ".part")
            partial.write_bytes(response.content)
            partial.rename(dest)
        return dest

    return get
