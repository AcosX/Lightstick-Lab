import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import patch
from lightstick_demo.discovery import IdentityError
from lightstick_demo.engine import Engine
from lightstick_demo.model import LogicalUpdate, LogicalState, RadioSettings
from lightstick_demo.protocols.registry import ProtocolRegistry
from lightstick_demo.protocol import build_d8_transaction, build_partition_frame
from lightstick_demo.scheduler import Scheduler
from lightstick_demo.state import StateStore
from test_cli_control import FakeTransport, FixedDiscovery

class EngineTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.store = StateStore(Path(self.directory.name))
        self.engine = Engine(self.store, protocol_id='protocol_d8')
        self.engine.transport = FakeTransport('test')
    def tearDown(self):
        self.engine.stop()
        self.directory.cleanup()
    def test_golden_d8_and_short(self):
        update = LogicalUpdate(('B',), (6,12,15), 'medium')
        plan = self.engine.preview(update)
        slots = [0xF00, 0x26CF] + [0]*7
        self.assertEqual(plan.commands[0][1]['durations_us'], list(build_d8_transaction(slots).durations_us))
        self.assertEqual([f[-2] for f in plan.frames], [2,1,0,2,1,0])
        self.engine.select_protocol('protocol_00')
        plan = self.engine.preview(LogicalUpdate(('A','P'), (15,0,0), 'solid', 0))
        self.assertEqual(plan.frames, (build_partition_frame(1,128),))
    def test_commit_and_protocol_restore(self):
        self.engine.execute_update(LogicalUpdate(('B',),(6,12,15)))
        self.engine.select_protocol('protocol_00')
        self.engine.select_protocol('protocol_d8')
        plan = self.engine.preview(LogicalUpdate(('A',),(0,15,0)))
        self.assertEqual(plan.next_state['slots'][1], 0x6CF)
    def test_old_state_migration_is_idempotent(self):
        self.store.path.write_text('{"d8_slots":[1,2,3,4,5,6,7,8,9]}')
        state = self.store.load_unlocked()
        self.store.save_unlocked(state)
        self.assertEqual(self.store.load_unlocked(), state)
        self.assertEqual(state['protocol_states']['protocol_d8']['slots'], list(range(1,10)))

    def test_preview_and_tx_reuse_discovery_but_read_fresh_state(self):
        update = LogicalUpdate(('A',), (1, 2, 3))
        with patch('lightstick_demo.plugin_registry.pkgutil.iter_modules', side_effect=AssertionError('不应重复扫描插件')):
            first = self.store.load_unlocked()
            first['protocol_states']['protocol_d8']['slots'][1] = 42
            self.assertEqual(self.engine.preview(update).next_state['slots'][1], 0)
            self.engine.execute_update(update)
            self.store.path.write_text('{"d8_slots":[0,5,0,0,0,0,0,0,0]}')
            self.assertEqual(self.engine.preview(update).next_state['slots'][1], 5)
            self.engine.execute_update(update)
            self.assertEqual(self.store.load_unlocked()['d8_slots'][:2], [0x123, 5])

    def test_new_store_discovers_protocols_independently(self):
        with patch('lightstick_demo.state.ProtocolRegistry', wraps=ProtocolRegistry) as discover:
            other = StateStore(self.store.directory)
            other.save_unlocked(other.load_unlocked())
            self.store.load_unlocked()
        discover.assert_called_once_with()

    def test_invalid_capability_no_tx(self):
        with self.assertRaisesRegex(ValueError, 'unsupported_zone = J'):
            self.engine.submit_update(LogicalUpdate(('J',),(1,2,3)))
        self.assertEqual(self.engine.status()['tx']['unsupported'], 1)
        self.assertEqual(self.engine.transport.calls, [])
    def test_failed_tx_retains_state(self):
        from lightstick_demo.transports import TransportError
        self.engine.transport = FakeTransport('test', responses=[TransportError('failed')])
        before = self.store.load_unlocked()
        with self.assertRaises(TransportError):
            self.engine.execute_update(LogicalUpdate(('B',),(1,2,3)))
        self.assertEqual(self.store.load_unlocked(), before)

class SchedulerTests(unittest.TestCase):
    def test_single_tx_latest_state_and_dedupe(self):
        started = threading.Event(); release = threading.Event(); sent = []
        def execute(state):
            sent.append(state)
            started.set()
            release.wait(2)
        scheduler = Scheduler(execute); scheduler.start()
        try:
            scheduler.submit((LogicalUpdate(('A',),(1,0,0)),))
            self.assertTrue(started.wait(2))
            for value in range(2,16):
                scheduler.submit((LogicalUpdate(('B',),(value,0,0)),))
                self.assertEqual(scheduler.status()['pending'], 1)
            release.set()
            self.assertTrue(scheduler.wait_idle(2))
            self.assertEqual(len(sent),2)
            self.assertEqual(dict(sent[-1].values)['B'].rgb, (15,0,0))
            self.assertFalse(scheduler.submit((LogicalUpdate(('B',),(15,0,0)),)))
        finally:
            release.set(); scheduler.stop()

class FailureConcurrencyTests(unittest.TestCase):
    def test_uncertain_tx_discards_pending_and_requires_recovery(self):
        from lightstick_demo.controller import TxOutcomeUncertainError
        started=threading.Event(); release=threading.Event(); calls=[]
        def execute(state):
            calls.append(state); started.set(); release.wait(2)
            raise TxOutcomeUncertainError('lost completion')
        scheduler=Scheduler(execute); scheduler.start()
        try:
            scheduler.submit((LogicalUpdate(('A',),(1,0,0)),)); self.assertTrue(started.wait(2))
            scheduler.submit((LogicalUpdate(('A',),(2,0,0)),)); release.set()
            self.assertTrue(scheduler.wait_idle(2)); self.assertEqual(len(calls),1)
            self.assertTrue(scheduler.status()['suspended'])
            with self.assertRaises(RuntimeError): scheduler.submit((LogicalUpdate(('A',),(3,0,0)),))
        finally: release.set(); scheduler.stop()
    def test_return_to_running_state_cancels_intermediate_pending(self):
        started=threading.Event(); release=threading.Event(); calls=[]
        def execute(state): calls.append(state); started.set(); release.wait(2)
        scheduler=Scheduler(execute); scheduler.start()
        try:
            first=LogicalUpdate(('A',),(1,0,0))
            scheduler.submit((first,)); self.assertTrue(started.wait(2))
            scheduler.submit((LogicalUpdate(('A',),(2,0,0)),)); scheduler.submit((first,))
            release.set(); self.assertTrue(scheduler.wait_idle(2)); self.assertEqual(len(calls),1)
        finally: release.set(); scheduler.stop()

class CommitFailureTests(unittest.TestCase):
    setUp = EngineTests.setUp
    tearDown = EngineTests.tearDown
    def test_commit_failure_suspends_without_retry(self):
        from unittest.mock import patch
        from lightstick_demo.state import StateError
        from lightstick_demo.controller import TxOutcomeUncertainError
        with patch.object(self.store, 'save_unlocked', side_effect=StateError('disk full')):
            with self.assertRaises(TxOutcomeUncertainError):
                self.engine.execute_update(LogicalUpdate(('B',),(2,3,4)))
        self.assertTrue(self.engine.status()['tx']['suspended'])
        with self.assertRaises(RuntimeError): self.engine.execute_update(LogicalUpdate(('B',),(2,3,4)))
        with self.assertRaises(RuntimeError): self.engine.select_protocol('protocol_00')
        self.assertEqual(sum(c[0]=='TX_PULSES' for c in self.engine.transport.calls),1)

class AttachTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.old = FakeTransport('old')
        self.new = FakeTransport('new')
        self.engine = Engine(
            StateStore(Path(directory.name)), discovery=FixedDiscovery([self.old]), protocol_id='protocol_d8'
        )
        self.addCleanup(self.engine.stop)
        self.found = self.engine.connect()

    def test_failed_disconnect_rejects_candidate_and_keeps_tx_suspended(self):
        self.engine.scheduler.suspend(RuntimeError('tx'))
        failure = OSError('old')

        def fail_close():
            self.assertIsNot(self.engine.transport, self.new)
            self.assertTrue(self.engine.status()['tx']['suspended'])
            raise failure

        with (
            patch.object(self.old, 'disconnect', side_effect=fail_close) as close_old,
            patch.object(self.new, 'disconnect', side_effect=OSError('new')) as close_new,
            self.assertRaises(OSError) as raised,
        ):
            self.engine.attach(self.new)
        self.assertIs(raised.exception, failure)
        close_old.assert_called_once_with()
        close_new.assert_called_once_with()
        self.assertIsNone(self.engine.transport)
        self.assertIsNone(self.engine.connection)
        self.assertFalse(self.engine.status()['connected'])
        self.assertTrue(self.engine.status()['tx']['suspended'])
        self.assertEqual(self.engine.status()['tx']['error'], 'tx')
        with self.assertRaisesRegex(RuntimeError, 'Engine stopped'):
            self.engine.submit_update(LogicalUpdate(('A',), (1, 2, 3)))

        recovered = FakeTransport('ok')
        self.engine.attach(recovered)
        self.assertIs(self.engine.transport, recovered)
        self.assertFalse(self.engine.status()['tx']['suspended'])
        self.assertTrue(self.engine.submit_update(LogicalUpdate(('A',), (1, 2, 3))))
        self.assertTrue(self.engine.scheduler.wait_idle(2))
        self.assertEqual(self.engine.status()['tx']['transmitted'], 1)

    def test_invalid_candidate_leaves_current_connection_intact(self):
        self.new.info = {}
        with self.assertRaises(IdentityError):
            self.engine.attach(self.new)
        self.assertTrue(self.new.disconnected)
        self.assertFalse(self.old.disconnected)
        self.assertIs(self.engine.transport, self.old)
        self.assertIs(self.engine.connection, self.found)

    def test_reattach_preserves_current_transport_and_discovery(self):
        self.engine.attach(self.old)
        self.assertFalse(self.old.disconnected)
        self.assertIs(self.engine.connection, self.found)
        self.old.info = {}
        with self.assertRaises(IdentityError):
            self.engine.attach(self.old)
        self.assertFalse(self.old.disconnected)
        self.assertIs(self.engine.transport, self.old)

    def test_manual_switch_clears_stale_discovery(self):
        self.engine.attach(self.new)
        self.assertTrue(self.old.disconnected)
        self.assertIs(self.engine.transport, self.new)
        self.assertFalse(self.new.disconnected)
        self.assertIsNone(self.engine.connection)
        self.assertIsNone(self.engine.connect())

class ReconnectTests(unittest.TestCase):
    def test_reconnect_drains_running_and_discards_pending_before_replacing_transport(self):
        started=threading.Event(); release=threading.Event()
        class BlockingTransport(FakeTransport):
            def request(self, command, args=None, timeout=8):
                if command == 'GET_TX_RESULT': started.set(); release.wait(2)
                return super().request(command,args,timeout)
        with tempfile.TemporaryDirectory() as directory:
            engine=Engine(StateStore(Path(directory)),protocol_id='protocol_d8')
            old=BlockingTransport('old'); new=FakeTransport('new'); engine.transport=old
            engine.submit_update(LogicalUpdate(('A',),(1,2,3)))
            self.assertTrue(started.wait(2))
            engine.submit_update(LogicalUpdate(('B',),(4,5,6)))
            errors=[]
            def reconnect():
                try: engine.attach(new)
                except Exception as exc: errors.append(exc)
            worker=threading.Thread(target=reconnect); worker.start()
            with engine.scheduler._condition:
                self.assertTrue(engine.scheduler._condition.wait_for(lambda: engine.scheduler._stopping, 2))
            release.set(); worker.join(3)
            self.assertFalse(worker.is_alive()); self.assertEqual(errors,[])
            self.assertIs(engine.transport,new); self.assertTrue(old.disconnected)
            self.assertEqual(sum(c[0]=='TX_PULSES' for c in old.calls),1)
            engine.stop()

class ManualStreamTests(unittest.TestCase):
    def test_explicit_action_waits_for_stream_then_transmits_and_stream_resumes(self):
        from test_cli_control import FakeTransport
        started=threading.Event(); release=threading.Event(); errors=[]
        class Blocking(FakeTransport):
            def request(self, command, args=None, timeout=8):
                if command=='GET_TX_RESULT' and not release.is_set():
                    started.set(); release.wait(3)
                return super().request(command,args,timeout)
        with tempfile.TemporaryDirectory() as directory:
            engine=Engine(StateStore(Path(directory)),protocol_id='protocol_d8')
            transport=Blocking('test'); engine.transport=transport
            engine.submit_update(LogicalUpdate(('A',),(1,0,0)))
            self.assertTrue(started.wait(2))
            engine.submit_update(LogicalUpdate(('A',),(2,0,0)))
            def manual():
                try: engine.execute_update(LogicalUpdate(('B',),(0,15,0)))
                except Exception as exc: errors.append(exc)
            worker=threading.Thread(target=manual); worker.start()
            with engine.scheduler._condition:
                self.assertTrue(engine.scheduler._condition.wait_for(lambda:engine.scheduler._stopping,2))
            release.set(); worker.join(3)
            self.assertFalse(worker.is_alive()); self.assertEqual(errors,[])
            self.assertEqual(sum(c[0]=='TX_PULSES' for c in transport.calls),2)
            engine.submit_update(LogicalUpdate(('C',),(0,0,15)))
            self.assertTrue(engine.scheduler.wait_idle(2))
            self.assertEqual(sum(c[0]=='TX_PULSES' for c in transport.calls),3)
            engine.stop()
