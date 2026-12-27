# SPDX-License-Identifier: AGPL-3.0-or-later
"""The split of the tests into parts for the pipeline (conftest.py, SHARD)."""
import pytest

import conftest


@pytest.mark.parametrize("parts", range(1, 9))
def test_every_test_is_in_exactly_one_part(parts):
    for index in range(100):
        assert sum(conftest.in_shard(index, part, parts) for part in range(1, parts + 1)) == 1


def test_the_parts_are_about_the_same_size():
    sizes = [sum(conftest.in_shard(index, part, 4) for index in range(1043)) for part in (1, 2, 3, 4)]
    assert sum(sizes) == 1043 and max(sizes) - min(sizes) <= 1


def test_spec():
    assert conftest.shard("1/1") == (1, 1)
    assert conftest.shard("2/4") == (2, 4)
    assert conftest.shard("4/4") == (4, 4)


@pytest.mark.parametrize("text", ["0/4", "5/4", "4", "/4", "2/", "a/4", "2/b", "-1/4", "2/4/1", "1/0", " 1/4", "²/4"])
def test_bad_spec(text):
    with pytest.raises(ValueError):
        conftest.shard(text)
