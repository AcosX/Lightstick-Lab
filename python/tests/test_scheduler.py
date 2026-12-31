# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 lightstick-control contributors
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from unittest.mock import Mock, patch

from lightstick_demo import controller
from lightstick_demo.model import LogicalUpdate
from lightstick_demo.scheduler import Scheduler


class SchedulerTests(unittest.TestCase):
    def test_uncertain_poll_clears_pending_and_requires_recovery(self) -> None:
        for failure in ({}, None, {"status": "?"}, controller.TransportError("io")):
            with self.subTest(failure=failure):
                first = LogicalUpdate(("A",), (1, 0, 0))
                second = LogicalUpdate(("A",), (0, 1, 0))
                commands = []

                def request(command, args, timeout):
                    commands.append(command)
                    if command == "TX_PULSES":
                        return {"request_id": "r"}
                    if command == "ABORT":
                        return {}
                    if command != "GET_TX_RESULT":
                        raise AssertionError(command)
                    if commands.count("GET_TX_RESULT") == 1:
                        # Coalesce back to the in-flight target before its poll fails.
                        scheduler.submit([second])
                        scheduler.submit([first])
                        if isinstance(failure, Exception):
                            raise failure
                        return failure
                    return {"status": "sent"}

                transport = Mock()
                transport.request.side_effect = request
                tx = controller.Controller(transport)
                scheduler = Scheduler(lambda _: tx.execute_commands([("TX_PULSES", {})]))
                scheduler.start()
                try:
                    scheduler.submit([first])
                    self.assertTrue(scheduler.wait_idle(5))
                    self.assertEqual(commands, ["TX_PULSES", "GET_TX_RESULT", "ABORT"])
                    status = scheduler.status()
                    self.assertEqual(status["coalesced"], 1)
                    self.assertEqual(status["failed"], 1)
                    self.assertTrue(status["suspended"])
                    self.assertEqual(status["pending"], 0)
                    with self.assertRaises(RuntimeError):
                        scheduler.submit([first])
                    with self.assertRaises(RuntimeError):
                        scheduler.reset()

                    scheduler.reset(recover=True)
                    self.assertTrue(scheduler.submit([first]))
                    self.assertTrue(scheduler.wait_idle(5))
                    self.assertEqual(scheduler.status()["transmitted"], 1)
                    self.assertEqual(commands[3:], ["TX_PULSES", "GET_TX_RESULT"])
                finally:
                    scheduler.stop()

    def test_explicit_terminal_failure_is_not_uncertain(self) -> None:
        for status in ("error", "failed", "aborted"):
            with self.subTest(status=status):
                transport = Mock()
                transport.request.side_effect = [{"request_id": "r"}, {"status": status}, {}]
                with self.assertRaises(controller.TransportError) as caught:
                    controller.Controller(transport).execute_commands([("TX_PULSES", {})])
                self.assertNotIsInstance(caught.exception, controller.TxOutcomeUncertainError)
                self.assertIn(status, str(caught.exception))

    def test_stop_preserves_worker_started_during_join(self) -> None:
        barrier = threading.Barrier(2, timeout=5)
        entered = threading.Event()
        release = threading.Event()
        workers = []

        def execute(_):
            workers.append(threading.current_thread())
            entered.set()
            if not release.wait(5):
                raise TimeoutError

        scheduler = Scheduler(execute)
        scheduler.start()
        old = scheduler._thread
        join = old.join
        restarted = None

        def pause_after_join():
            join(timeout=5)
            barrier.wait()
            barrier.wait()

        try:
            with patch.object(old, "join", side_effect=pause_after_join), ThreadPoolExecutor(1) as pool:
                stopping = pool.submit(scheduler.stop)
                barrier.wait()
                self.assertFalse(old.is_alive())
                scheduler.start()
                restarted = scheduler._thread
                barrier.wait()
                stopping.result(timeout=5)

            self.assertIs(scheduler._thread, restarted)
            scheduler.start()
            self.assertIs(scheduler._thread, restarted)
            scheduler.submit([LogicalUpdate(("A",))])
            self.assertTrue(entered.wait(5))
            scheduler.submit([LogicalUpdate(("B",))])
            self.assertFalse(scheduler.wait_idle(0))
            release.set()
            self.assertTrue(scheduler.wait_idle(5))
            self.assertEqual(workers, [restarted, restarted])
        finally:
            release.set()
            scheduler.stop()
            if restarted is not None:
                restarted.join(timeout=5)
                self.assertFalse(restarted.is_alive())
