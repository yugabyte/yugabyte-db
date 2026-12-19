#!/bin/python3

from unittest import TestCase
from unittest.mock import MagicMock, patch

from ybops.utils import retry_operation_for_timeout, MAX_RETRIES


@patch("ybops.utils.time.sleep")
class TestRetryOperationForTimeout(TestCase):
    def test_runs_the_operation_without_the_checks_as_arguments(self, _):
        operation = MagicMock(return_value="done")

        result = retry_operation_for_timeout(
            operation, "vol-1", operation_name="op",
            precondition_check=lambda: False, postcondition_check=lambda: False)

        self.assertEqual(result, "done")
        operation.assert_called_once_with("vol-1")

    def test_waits_while_in_progress_and_skips_the_operation_once_done(self, sleep):
        in_progress = iter([True, False])
        operation = MagicMock()

        retry_operation_for_timeout(
            operation, operation_name="op",
            precondition_check=lambda: next(in_progress),
            postcondition_check=lambda: True)

        operation.assert_not_called()
        sleep.assert_called_once()

    def test_skips_the_operation_when_already_done(self, _):
        operation = MagicMock()
        precondition = MagicMock(return_value=False)
        postcondition = MagicMock(return_value=True)

        retry_operation_for_timeout(
            operation, operation_name="op",
            precondition_check=precondition, postcondition_check=postcondition)

        operation.assert_not_called()
        postcondition.assert_called_once()

    def test_raises_when_still_in_progress_after_every_attempt(self, sleep):
        operation = MagicMock()

        with self.assertRaises(TimeoutError):
            retry_operation_for_timeout(
                operation, operation_name="op",
                precondition_check=lambda: True, postcondition_check=lambda: False)

        operation.assert_not_called()
        self.assertEqual(sleep.call_count, MAX_RETRIES)
