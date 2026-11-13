"""檢查模型的記憶體語意、反例有效性與不完整探索的退出狀態。"""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("ipc_protocol_model", ROOT / "model/check.py")
model = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = model
spec.loader.exec_module(model)


class MemorySemanticsTests(unittest.TestCase):
    def setUp(self):
        self.config = model.Config(memory_model="TSO")
        self.state = model.initial_state(self.config)

    def test_load_forwards_latest_same_address_only_to_its_owner(self):
        state = self.state._replace(buffers=(
            ((model.TAIL, 1), (model.NE, 7), (model.TAIL, 2)), (), ()))
        self.assertEqual(model.load(state, 0, model.TAIL), 2)
        self.assertEqual(model.load(state, 0, model.NE), 7)
        self.assertEqual(model.load(state, 1, model.TAIL), 0)
        self.assertEqual(state.memory[model.TAIL], 0)

    def test_only_oldest_store_drains_and_finished_actor_can_drain(self):
        state = self.state._replace(actors=(model.Actor(model.END),) * 3,
                                   buffers=(((model.TAIL, 1), (model.NE, 2)), (), ()))
        edges = model.successors(self.config, state)
        self.assertEqual(len(edges), 1)
        following = edges[0].state
        self.assertEqual(following.memory[model.TAIL], 1)
        self.assertEqual(following.memory[model.NE], 0)
        self.assertEqual(following.buffers[0], ((model.NE, 2),))
        self.assertEqual(state.buffers[0], ((model.TAIL, 1), (model.NE, 2)))

    def test_barrier_operations_wait_for_independent_drains(self):
        state = self.state._replace(buffers=(((model.TAIL, 1),), (), ()))
        self.assertIsNone(model.memory_store(self.config, state, 0, model.NEW, 1,
                                             model.Actor(model.END), strong=True))
        self.assertIsNone(model.atomic_increment(self.config, state, 0, model.NE,
                                                 model.Actor(model.END)))
        for pc, forbidden in ((model.W_WAIT, "P.futex_wait"), (model.P_WAKE, "P.futex_wake")):
            with self.subTest(operation=forbidden):
                current = model.update_actor(state, 0, model.Actor(pc))
                edges = model.successors(self.config, current)
                self.assertFalse(any(edge.action.startswith(forbidden) for edge in edges))
                self.assertTrue(any("store_buffer_flush" in edge.action for edge in edges))

    def test_ended_actors_with_pending_stores_are_not_terminal(self):
        state = self.state._replace(actors=(model.Actor(model.END),) * 3)
        self.assertTrue(model.terminal(state))
        self.assertFalse(model.terminal(state._replace(buffers=(((model.PDONE, 1),), (), ()))))

    def test_controller_await_does_not_hide_two_sleeping_workers(self):
        state = self.state._replace(actors=(model.Actor(model.W_SLEEP), model.Actor(model.W_SLEEP),
                                           model.Actor(model.K_AWAIT)))
        self.assertEqual(model.successors(self.config, state), [])
        self.assertFalse(model.terminal(state))


class ExplorationTests(unittest.TestCase):
    def test_controls_do_not_fail_just_because_of_variant_name(self):
        controls = (model.Config("cond_plain_store", "SC", 1, 2, 1),
                    model.Config("no_autoflush", "SC", 1, 2, 1),
                    model.Config("always", "SC", 1, 2, 2),
                    model.Config("cond_seqcst", "SC", 1, 2, 2))
        for config in controls:
            with self.subTest(config=config):
                result = model.explore(config)
                self.assertEqual(result["result"], "PASS")
                self.assertTrue(result["exhaustive"])
                self.assertGreater(result["terminal_states"], 0)

    def test_negative_witnesses_replay_as_real_transitions(self):
        cases = (model.Config("cond_plain_store", "TSO"),
                 model.Config("cond_no_recheck"),
                 model.Config("always_epoch_after_recheck"),
                 model.Config("eos_tail_then_state"),
                 model.Config("no_autoflush", "SC", 1, 2, 2))
        for config in cases:
            with self.subTest(config=config):
                result = model.explore(config)
                self.assertEqual(result["result"], "FAIL")
                self.assertTrue(result["counterexample"])
                state = model.initial_state(config)
                violation = None
                for step in result["counterexample"]:
                    matching = [edge for edge in model.successors(config, state)
                                if edge.action == step["action"]]
                    self.assertEqual(len(matching), 1, step)
                    state = matching[0].state
                    violation = matching[0].violation
                self.assertEqual(model.snapshot(state), result["failure_state"])
                if result["reason"] == "deadlock":
                    self.assertEqual(model.successors(config, state), [])
                    self.assertFalse(model.terminal(state))
                else:
                    self.assertEqual(violation or model.state_violation(config, state), result["reason"])

    def test_early_consumer_end_is_checked_before_other_actors_end(self):
        config = model.Config()
        state = model.update_actor(model.initial_state(config), 1, model.Actor(model.END, count=1))
        self.assertIn("incomplete delivery", model.state_violation(config, state))
        self.assertNotEqual(state.actors[0].pc, model.END)

    def test_state_budget_is_incomplete_even_if_pass_was_expected(self):
        result = model.explore(model.Config(), max_states=1)
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertFalse(result["matched"])
        self.assertFalse(result["exhaustive"])


class ModelCliTests(unittest.TestCase):
    def run_cli(self, *arguments):
        return subprocess.run([sys.executable, "-B", str(ROOT / "model/check.py"), *arguments],
                              cwd=ROOT, capture_output=True, text=True, check=False)

    def test_unknown_expectation_cannot_turn_a_real_failure_into_success(self):
        args = ("--variant", "eos_tail_then_state", "--messages", "1", "--json")
        result = self.run_cli(*args)
        report = json.loads(result.stdout)
        self.assertEqual(report["cases"][0]["result"], "FAIL")
        self.assertIsNone(report["cases"][0]["expected"])
        self.assertEqual(report["status"], "FAIL")
        self.assertNotEqual(result.returncode, 0)
        expected_failure = self.run_cli(*args, "--expect", "FAIL")
        self.assertEqual(expected_failure.returncode, 0, expected_failure.stderr)
        self.assertTrue(json.loads(expected_failure.stdout)["cases"][0]["matched"])

    def test_invalid_parameters_and_incomplete_exploration_exit_nonzero(self):
        for args in (("--capacity", "0"), ("--messages", "-1"), ("--batch", "0"),
                     ("--max-states", "0"), ("--max-states", "1")):
            with self.subTest(args=args):
                result = self.run_cli(*args)
                self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
