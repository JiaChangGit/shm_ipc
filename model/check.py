#!/usr/bin/env python3
"""窮舉 PLAN §16 的等待、EOS 與 staged flush 小模型。"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import sys
import time
from typing import NamedTuple

RUNNING, DRAINING = 0, 1
STATE, HEAD, TAIL, NE, NF, NEW, NFW, PDONE = range(8)
SLOTS = 8
MEMORY_NAMES = ("state", "head", "tail", "ne_epoch", "nf_epoch",
                "ne_waiters", "nf_waiters", "p_done")
P_BEGIN, P_HEAD, P_WRITE, P_PUBLISH, P_NOTIFY, P_BUMP, P_WAKE, P_DONE = range(8)
C_BEGIN, C_SECOND, C_SLOT, C_RELEASE, C_NOTIFY, C_BUMP, C_WAKE = range(10, 17)
W_STATE, W_PEER, W_REGISTER, W_EPOCH, W_RECHECK_STATE, W_RECHECK_PEER, W_WAIT, W_CLEAR, W_SLEEP = range(20, 29)
K_AWAIT, K_STATE, K_BUMP, K_WAKE = range(40, 44)
END = 99
VARIANTS = ("always", "cond_seqcst", "cond_plain_store", "cond_no_recheck",
            "always_epoch_after_recheck", "eos_tail_then_state", "no_autoflush")
PARAMETERS = ((1, 2, 1), (2, 3, 1), (2, 3, 2))


@dataclass(frozen=True)
class Config:
    variant: str = "always"
    memory_model: str = "SC"
    capacity: int = 1
    messages: int = 2
    batch: int = 1

    def __post_init__(self):
        if self.variant not in VARIANTS or self.memory_model not in {"SC", "TSO"}:
            raise ValueError("unknown variant or memory model")
        if any(type(v) is not int or v < 1 for v in (self.capacity, self.messages, self.batch)):
            raise ValueError("capacity, messages and batch must be positive integers")

    @property
    def conditional(self):
        return self.variant in {"cond_seqcst", "cond_plain_store", "cond_no_recheck"}

    @property
    def strong(self):
        return self.conditional and self.variant != "cond_plain_store"


class Actor(NamedTuple):
    pc: int
    count: int = 0
    published: int = 0
    snapshot: int = 0
    epoch: int = 0
    ret: int = 0


class State(NamedTuple):
    memory: tuple[int, ...]
    actors: tuple[Actor, Actor, Actor]
    buffers: tuple[tuple[tuple[int, int], ...], ...]


class Transition(NamedTuple):
    action: str
    state: State
    violation: str | None = None


def initial_state(config: Config) -> State:
    return State((RUNNING, 0, 0, 0, 0, 0, 0, 0) + (-1,) * config.capacity,
                 (Actor(P_BEGIN), Actor(C_BEGIN), Actor(K_AWAIT)), ((), (), ()))


def load(state: State, actor: int, address: int) -> int:
    for buffered_address, value in reversed(state.buffers[actor]):
        if buffered_address == address:
            return value
    return state.memory[address]


def update_actor(state: State, actor: int, value: Actor) -> State:
    actors = list(state.actors)
    actors[actor] = value
    return state._replace(actors=tuple(actors))


def memory_store(config: Config, state: State, actor: int, address: int,
                 value: int, next_actor: Actor, strong: bool = False) -> State | None:
    if config.memory_model == "TSO" and strong and state.buffers[actor]:
        return None
    result = update_actor(state, actor, next_actor)
    if config.memory_model == "TSO" and not strong:
        buffers = list(result.buffers)
        buffers[actor] += ((address, value),)
        return result._replace(buffers=tuple(buffers))
    memory = list(result.memory)
    memory[address] = value
    return result._replace(memory=tuple(memory))


def atomic_increment(config: Config, state: State, actor: int, address: int,
                     next_actor: Actor) -> State | None:
    if config.memory_model == "TSO" and state.buffers[actor]:
        return None
    return memory_store(config, state, actor, address, state.memory[address] + 1,
                        next_actor, strong=True)


def ready(config: Config, actor: int, local: Actor, peer: int) -> bool:
    if actor == 0:
        return local.snapshot != RUNNING or local.count - peer < config.capacity
    return local.snapshot == DRAINING or peer > local.count


def begin_pc(actor: int) -> int:
    return P_BEGIN if actor == 0 else C_BEGIN


def notify_pc(config: Config, actor: int) -> int:
    if actor == 0:
        return P_NOTIFY if config.conditional else P_BUMP
    return C_NOTIFY if config.conditional else C_BUMP


def wake(config: Config, state: State, actor: int, next_actor: Actor,
         target: int) -> State | None:
    if config.memory_model == "TSO" and state.buffers[actor]:
        return None
    result = update_actor(state, actor, next_actor)
    local = result.actors[target]
    if local.pc == W_SLEEP:
        pc = W_CLEAR if config.conditional else W_STATE
        result = update_actor(result, target, local._replace(pc=pc, epoch=0,
                              ret=W_STATE if config.conditional else 0))
    return result


def successors(config: Config, state: State) -> list[Transition]:
    transitions = []

    def add(action: str, result: State | None, violation: str | None = None):
        if result is not None:
            transitions.append(Transition(action, result, violation))

    # 已結束的 actor 仍可把已發出的 store 傳播出去。每次只清一筆 FIFO。
    if config.memory_model == "TSO":
        for who, buffer in enumerate(state.buffers):
            if buffer:
                address, value = buffer[0]
                memory = list(state.memory)
                memory[address] = value
                buffers = list(state.buffers)
                buffers[who] = buffer[1:]
                name = MEMORY_NAMES[address] if address < SLOTS else f"slot[{address - SLOTS}]"
                add(f"{'PCK'[who]}.store_buffer_flush {name}={value}",
                    state._replace(memory=tuple(memory), buffers=tuple(buffers)))

    for who in (0, 1):
        local = state.actors[who]
        pc = local.pc
        role = "PC"[who]
        epoch_address = NF if who == 0 else NE
        waiter_address = NFW if who == 0 else NEW
        peer_address = HEAD if who == 0 else TAIL
        start = begin_pc(who)
        if pc == P_BEGIN and who == 0:
            value = load(state, who, STATE)
            violation = "producer operated outside RUNNING" if value != RUNNING else None
            add(f"P.load state={value}", update_actor(state, who, local._replace(pc=P_HEAD)), violation)
        elif pc == P_HEAD and who == 0:
            value = load(state, who, HEAD)
            used = local.count - value
            if used == config.capacity:
                if config.variant != "no_autoflush" and local.count > local.published:
                    next_local = local._replace(pc=P_PUBLISH, ret=W_STATE)
                else:
                    next_local = local._replace(pc=W_STATE)
            else:
                next_local = local._replace(pc=P_WRITE)
            violation = "producer head range invalid" if not 0 <= used <= config.capacity else None
            add(f"P.load head={value}; used={used}", update_actor(state, who, next_local), violation)
        elif pc == P_WRITE and who == 0:
            position = local.count
            count = position + 1
            publish = count == config.messages or count - local.published >= config.batch
            next_local = local._replace(count=count, pc=P_PUBLISH if publish else P_BEGIN,
                         ret=(P_DONE if count == config.messages else P_BEGIN) if publish else 0)
            violation = "producer wrote an unreleased slot" if position - state.memory[HEAD] >= config.capacity else None
            add(f"P.store slot[{position % config.capacity}]={position}; stage",
                memory_store(config, state, who, SLOTS + position % config.capacity,
                             position, next_local), violation)
        elif pc == P_PUBLISH and who == 0:
            add(f"P.store tail={local.count}", memory_store(config, state, who, TAIL,
                local.count, local._replace(pc=notify_pc(config, who), published=local.count), config.strong))
        elif pc == P_NOTIFY and who == 0:
            value = load(state, who, NEW)
            next_local = local._replace(pc=P_BUMP) if value else local._replace(pc=local.ret, ret=0)
            add(f"P.load ne_waiters={value}; {'notify' if value else 'skip notify'}",
                update_actor(state, who, next_local))
        elif pc == P_BUMP and who == 0:
            add("P.fetch_add ne_epoch", atomic_increment(config, state, who, NE, local._replace(pc=P_WAKE)))
        elif pc == P_WAKE and who == 0:
            add("P.futex_wake ne_epoch", wake(config, state, who,
                local._replace(pc=local.ret, ret=0), 1))
        elif pc == P_DONE and who == 0:
            add("P.store p_done=1; end", memory_store(config, state, who, PDONE, 1, Actor(END, local.count, local.published)))
        elif pc == C_BEGIN and who == 1:
            address = TAIL if config.variant == "eos_tail_then_state" else STATE
            value = load(state, who, address)
            add(f"C.load {MEMORY_NAMES[address]}={value}",
                update_actor(state, who, local._replace(pc=C_SECOND, snapshot=value)))
        elif pc == C_SECOND and who == 1:
            reversed_eos = config.variant == "eos_tail_then_state"
            address = STATE if reversed_eos else TAIL
            value = load(state, who, address)
            lifecycle = value if reversed_eos else local.snapshot
            tail = local.snapshot if reversed_eos else value
            available = tail - local.count
            if available > 0:
                next_pc = C_SLOT
            elif lifecycle == DRAINING:
                next_pc = END
            else:
                next_pc = W_STATE
            violation = "consumer tail range invalid" if not 0 <= available <= config.capacity else None
            add(f"C.load {MEMORY_NAMES[address]}={value}; available={available}",
                update_actor(state, who, local._replace(pc=next_pc, snapshot=0)), violation)
        elif pc == C_SLOT and who == 1:
            position = local.count
            value = load(state, who, SLOTS + position % config.capacity)
            violation = None
            if position >= state.memory[TAIL]:
                violation = "consumer read an unpublished slot"
            elif value != position:
                violation = f"delivery sequence mismatch: expected {position}, got {value}"
            add(f"C.load slot[{position % config.capacity}]={value}; receive",
                update_actor(state, who, local._replace(pc=C_RELEASE, count=position + 1)), violation)
        elif pc == C_RELEASE and who == 1:
            add(f"C.store head={local.count}; release", memory_store(config, state, who, HEAD,
                local.count, local._replace(pc=notify_pc(config, who)), config.strong))
        elif pc == C_NOTIFY and who == 1:
            value = load(state, who, NFW)
            add(f"C.load nf_waiters={value}; {'notify' if value else 'skip notify'}",
                update_actor(state, who, local._replace(pc=C_BUMP if value else C_BEGIN)))
        elif pc == C_BUMP and who == 1:
            add("C.fetch_add nf_epoch", atomic_increment(config, state, who, NF, local._replace(pc=C_WAKE)))
        elif pc == C_WAKE and who == 1:
            add("C.futex_wake nf_epoch", wake(config, state, who, local._replace(pc=C_BEGIN), 0))
        elif pc in {W_STATE, W_RECHECK_STATE}:
            value = load(state, who, STATE)
            next_pc = W_PEER if pc == W_STATE else W_RECHECK_PEER
            add(f"{role}.wait.load state={value}",
                update_actor(state, who, local._replace(pc=next_pc, snapshot=value)))
        elif pc in {W_PEER, W_RECHECK_PEER}:
            value = load(state, who, peer_address)
            satisfied = ready(config, who, local, value)
            if satisfied:
                if pc == W_RECHECK_PEER and config.conditional:
                    next_local = local._replace(pc=W_CLEAR, ret=start, snapshot=0)
                else:
                    next_local = local._replace(pc=start, epoch=0, snapshot=0)
            else:
                if pc == W_RECHECK_PEER:
                    next_pc = W_EPOCH if config.variant == "always_epoch_after_recheck" else W_WAIT
                elif config.conditional:
                    next_pc = W_REGISTER
                else:
                    next_pc = W_RECHECK_STATE if config.variant == "always_epoch_after_recheck" else W_EPOCH
                next_local = local._replace(pc=next_pc, snapshot=0)
            add(f"{role}.wait.load {MEMORY_NAMES[peer_address]}={value}; ready={int(satisfied)}",
                update_actor(state, who, next_local))
        elif pc == W_REGISTER:
            add(f"{role}.store {MEMORY_NAMES[waiter_address]}=1",
                memory_store(config, state, who, waiter_address, 1,
                             local._replace(pc=W_EPOCH), config.strong))
        elif pc == W_EPOCH:
            value = load(state, who, epoch_address)
            skip_recheck = config.variant in {"cond_no_recheck", "always_epoch_after_recheck"}
            add(f"{role}.load {MEMORY_NAMES[epoch_address]}={value}",
                update_actor(state, who, local._replace(pc=W_WAIT if skip_recheck else W_RECHECK_STATE, epoch=value)))
        elif pc == W_WAIT:
            if config.memory_model != "TSO" or not state.buffers[who]:
                actual = state.memory[epoch_address]
                equal = actual == local.epoch
                next_pc = W_SLEEP if equal else (W_CLEAR if config.conditional else W_STATE)
                next_local = local._replace(pc=next_pc, epoch=0,
                             ret=W_STATE if not equal and config.conditional else 0)
                add(f"{role}.futex_wait {MEMORY_NAMES[epoch_address]} expected={local.epoch} actual={actual}; {'sleep' if equal else 'EAGAIN'}",
                    update_actor(state, who, next_local))
        elif pc == W_CLEAR:
            add(f"{role}.store {MEMORY_NAMES[waiter_address]}=0",
                memory_store(config, state, who, waiter_address, 0,
                             local._replace(pc=local.ret, ret=0, epoch=0)))

    local = state.actors[2]
    if local.pc == K_AWAIT:
        # guarded await：讀到 0 不產生忙輪詢 self-loop，否則會掩蓋真正的睡死。
        value = load(state, 2, PDONE)
        if value == 1:
            add("K.load p_done=1", update_actor(state, 2, local._replace(pc=K_STATE)))
    elif local.pc == K_STATE:
        add("K.store state=DRAINING", memory_store(config, state, 2, STATE, DRAINING,
                                                   local._replace(pc=K_BUMP)))
    elif local.pc == K_BUMP:
        add("K.fetch_add ne_epoch", atomic_increment(config, state, 2, NE, local._replace(pc=K_WAKE)))
    elif local.pc == K_WAKE:
        add("K.futex_wake ne_epoch; end", wake(config, state, 2, Actor(END), 1))
    return transitions


def terminal(state: State) -> bool:
    return all(actor.pc == END for actor in state.actors) and not any(state.buffers)


def state_violation(config: Config, state: State) -> str | None:
    if state.actors[1].pc == END and state.actors[1].count != config.messages:
        return f"incomplete delivery: received {state.actors[1].count} of {config.messages}"
    used = state.memory[TAIL] - state.memory[HEAD]
    if not 0 <= used <= config.capacity:
        return f"shared occupancy outside bounds: {used}"
    return None


def snapshot(state: State) -> dict:
    return {"memory": {**dict(zip(MEMORY_NAMES, state.memory[:SLOTS])),
                       "slots": list(state.memory[SLOTS:])},
            "actors": {name: actor._asdict() for name, actor in zip("PCK", state.actors)},
            "store_buffers": {name: [[MEMORY_NAMES[a] if a < SLOTS else f"slot[{a - SLOTS}]", v]
                                      for a, v in buffer]
                              for name, buffer in zip("PCK", state.buffers)}}


def expected_result(config: Config) -> str | None:
    parameters = (config.capacity, config.messages, config.batch)
    if parameters in PARAMETERS:
        if config.variant in {"always", "cond_seqcst"}:
            return "PASS"
        if config.variant == "cond_plain_store" and config.memory_model == "TSO":
            return "FAIL"
        if config.variant in {"cond_no_recheck", "always_epoch_after_recheck", "eos_tail_then_state"} and config.memory_model == "SC":
            return "FAIL"
    if config.variant == "no_autoflush" and config.memory_model == "SC" and parameters == (1, 2, 2):
        return "FAIL"
    return None


def explore(config: Config, max_states: int = 1_000_000, expected: str | None = None) -> dict:
    if type(max_states) is not int or max_states < 1:
        raise ValueError("max_states must be a positive integer")
    started = time.monotonic()
    first = initial_state(config)
    visited = {first}
    # iterator stack 保留目前 DFS 路徑，不為每個已訪狀態保存 parent 與完整 trace。
    stack = [(first, iter(successors(config, first)))]
    path = []
    transitions = 0
    terminals = 0
    deepest = 0
    reason = None
    result = "PASS"
    trace = []
    failure_state = None
    while stack:
        state, iterator = stack[-1]
        violation = state_violation(config, state)
        if violation:
            result, reason, trace, failure_state = "FAIL", violation, list(path), state
            break
        try:
            edge = next(iterator)
        except StopIteration:
            # 無後繼但不是終態才是 deadlock；有邊但全已訪問不是 deadlock。
            outgoing = successors(config, state)
            if not outgoing:
                if terminal(state):
                    terminals += 1
                else:
                    result, reason, trace, failure_state = "FAIL", "deadlock", list(path), state
                    break
            stack.pop()
            if path:
                path.pop()
            continue
        transitions += 1
        if edge.violation:
            result, reason, trace, failure_state = "FAIL", edge.violation, path + [edge.action], edge.state
            break
        if edge.state in visited:
            continue
        if len(visited) >= max_states:
            result, reason = "INCOMPLETE", "state limit reached before exhaustive completion"
            break
        visited.add(edge.state)
        path.append(edge.action)
        deepest = max(deepest, len(path))
        stack.append((edge.state, iter(successors(config, edge.state))))
    if result == "PASS" and terminals == 0:
        result, reason = "FAIL", "no complete terminal execution reachable"
    expectation = expected if expected is not None else expected_result(config)
    return {"variant": config.variant, "memory_model": config.memory_model,
            "parameters": {"capacity": config.capacity, "messages": config.messages, "batch": config.batch},
            "result": result, "expected": expectation,
            "matched": result == expectation if expectation is not None else None,
            "exhaustive": result == "PASS", "states": len(visited),
            "transitions": transitions, "terminal_states": terminals, "max_depth": deepest,
            "elapsed_seconds": round(time.monotonic() - started, 6),
            "reason": reason, "counterexample": [{"step": i + 1, "action": action}
                                                    for i, action in enumerate(trace)],
            "failure_state": snapshot(failure_state) if failure_state is not None else None}


def all_cases() -> list[Config]:
    cases = [Config(variant, memory, *parameters)
             for variant in ("always", "cond_seqcst") for memory in ("SC", "TSO")
             for parameters in PARAMETERS]
    cases += [Config(variant, memory, *parameters)
              for variant, memory in (("cond_plain_store", "TSO"), ("cond_no_recheck", "SC"),
                                      ("always_epoch_after_recheck", "SC"), ("eos_tail_then_state", "SC"))
              for parameters in PARAMETERS]
    cases.append(Config("no_autoflush", "SC", 1, 2, 2))
    return cases


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Exhaustively explore bounded IPC protocol interleavings.")
    parser.add_argument("--all", action="store_true", help="Run the 25 PLAN acceptance cases")
    parser.add_argument("--variant", choices=VARIANTS, default="always")
    parser.add_argument("--memory-model", choices=("SC", "TSO"), default="SC")
    parser.add_argument("--capacity", type=int, default=1)
    parser.add_argument("--messages", type=int, default=2)
    parser.add_argument("--batch", type=int, default=1)
    parser.add_argument("--max-states", type=int, default=1_000_000)
    parser.add_argument("--expect", choices=("PASS", "FAIL"), help="Expected result for a custom single case")
    parser.add_argument("--json", action="store_true", help="Write machine-readable JSON to stdout")
    parser.add_argument("--output", type=Path, help="Save the same report as JSON")
    args = parser.parse_args(argv)
    if args.all and args.expect:
        parser.error("--expect is only valid for a single case")
    try:
        cases = all_cases() if args.all else [Config(args.variant, args.memory_model, args.capacity, args.messages, args.batch)]
        reports = [explore(case, args.max_states, args.expect) for case in cases]
    except ValueError as exc:
        parser.error(str(exc))
    passed = all(report["result"] != "INCOMPLETE" and
                 (report["matched"] is True if report["expected"] is not None
                  else report["result"] == "PASS") for report in reports)
    report = {"status": "PASS" if passed else "FAIL", "cases": reports,
              "scope": "Bounded SC/FIFO-TSO model without timeout or scheduler-fairness proof; not C/C++/Rust memory-model validation"}
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        for case in reports:
            p = case["parameters"]
            print(f"{case['variant']} {case['memory_model']} capacity={p['capacity']} M={p['messages']} B={p['batch']} states={case['states']} result={case['result']} expected={case['expected']} matched={case['matched']}")
            if case["reason"]:
                print(f"  reason: {case['reason']}")
            for step in case["counterexample"]:
                print(f"  {step['step']:03d} {step['action']}")
        print(f"{report['status']} cases={len(reports)}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
