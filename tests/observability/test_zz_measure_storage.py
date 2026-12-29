"""Draft only: runs the storage measurement in the CI job, after the suite, and prints it."""

import pytest

from tests.observability import measure_storage


def test_measure_storage(capsys: pytest.CaptureFixture[str]) -> None:
    with capsys.disabled():
        print()
        assert measure_storage.main([]) == 0, "see MEASUREMENT FAILED above"
