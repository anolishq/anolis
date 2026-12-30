# Write an automation tree

This page builds one behavior tree in four steps. The machine is the simulated
temperature controller `sim0/tempctl0`, and the tree holds it at the
`temp_setpoint` parameter by switching its relays. Each step is a complete tree
that you can copy and run. A test loads every tree on this page, runs it on the
simulator and checks what the device does.

[Automation](automation.md) is the reference for modes, parameters and what each
node does, and [Automation nodes](automation-nodes.md) lists the ports. Read
[Safety](safety.md) before you run a tree on real hardware. No tree here limits the
heating when the sensor reads low but is still marked `OK`: a real heater needs a
cut-out that does not depend on this sensor or on the runtime.

## Set up

Do [the simulator quickstart](quickstart-simulator.md) up to the point where
`examples/automation/` runs, then go to `FAULT` and stop that runtime. Save each
tree below as `examples/automation/hold-temperature.xml`, and in
`examples/automation/anolis-runtime.yaml` replace the `automation` block with
this one. Leave the rest, the `safety` block included.

<!-- validate: runtime-config fragment -->

```yaml
automation:
  enabled: true
  behavior_tree: hold-temperature.xml
  parameters:
    - name: temp_setpoint
      type: double
      default: 30.0
      min: 20.0
      max: 60.0
  mode_transition_hooks:
    before_transition:
      - from: AUTO
        calls:
          # set_relay is refused in closed mode, so open comes first.
          - device_handle: sim0/tempctl0
            function_name: set_mode
            args: { mode: open }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 1, state: false }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 2, state: false }
      - from: MANUAL
        calls:
          - device_handle: sim0/tempctl0
            function_name: set_mode
            args: { mode: open }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 1, state: false }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 2, state: false }
```

- **`max` is the limit on what an operator can ask for.** The runtime refuses a
  `POST` above it. The temperature goes over it by what the control overshoots,
  so leave room.
- **`from: AUTO`** turns the heat off on every change of mode out of `AUTO`. One is a
  fault, and the runtime refuses `AUTO` without a hook for it. The other is an operator
  going to `MANUAL`: that stops the tree and not the device, so a relay the tree left
  on would stay on, with nothing watching the temperature.
- **If the device refuses the calls, the change to `MANUAL` is refused too.** The
  tree goes on running and can go on heating. Go to `FAULT` or use the software stop.
- **`FAULT` answers `200 OK` even when the device refused the calls or never answered.**
  The tree stops, but a relay can still be on, with nothing to turn it off. The reply
  lists the calls that failed in `failed_actions`, but look at the relays in any case.
  If one is still on, or the device shows no reading, cut its power. The software stop
  makes the same calls and says when they failed with `safe_state_achieved: false`.
- **`from: MANUAL`** makes every run start from a known state: open mode, both relays
  off. It also runs on the way from `MANUAL` to `IDLE` and `FAULT`, so its calls must
  only turn things off. A call that switches something on needs `to: AUTO`.
- **The `safety` block** is what the software stop uses. The hooks do not replace it,
  and it [does not replace them](automation.md#runtime-parameters).

### Stopping the runtime does not turn the heat off

Ctrl+C, `systemctl stop`, a crash and a runtime that hangs are not changes of mode: no
hook runs, no safe state, no call to a device. An output the tree left on can stay
on. What happens then is up to [each provider](rfcs/controller-loss.md#the-problem)
and the device's own watchdog, until the next start runs the
[`safety` block](safety.md#outputs-at-startup). The simulator hides this, because
its device ends with it.

So each time you load the next tree:

1. Go to `FAULT`, or `MANUAL`. Look at `relay1_state` and `relay2_state`: if one is
   still on, or there is no reading, cut the device's power.
2. Stop the runtime, save the new tree and run `--check-config`.
3. Start the runtime and go to `MANUAL`, then `AUTO`.

The quickstart has the commands. This one changes the target:

```bash
curl -s -X POST http://127.0.0.1:8080/v0/parameters \
  -H 'Content-Type: application/json' -d '{"name": "temp_setpoint", "value": 45}'
```

## What a tick is

In `AUTO` the runtime runs the whole tree from its root, `tick_rate_hz` times a
second (10 by default). One such pass is a tick. In every other mode the tree does
not run.

Every Anolis node is synchronous: it does its work and returns `SUCCESS` or
`FAILURE` before the tick goes on, and never `RUNNING`. So each tick starts at
the root, checks the readings again and decides again. Nothing is left over from
the last tick except what is on the blackboard and in the nodes that keep time.

Two things follow:

- **A call holds up the tick.** `CallDevice` waits for the device's answer, or for
  one or two of the provider's `timeout_ms`, and no other part of the tree runs
  meanwhile.
- **Do not put a `Sleep` in a control tree.** `Sleep` is one of
  BehaviorTree.CPP's own nodes, and it does return `RUNNING`. A `Sequence` then goes
  back to the `Sleep` on the next tick and skips the checks before it until the
  time is up. Use the nodes that tell the time and return at once:
  `EmitOnChangeOrInterval`, `PeriodicPulseWindow` and `RequestedPulseWindow`.

A tick does not read the device. It reads the last value the runtime polled
(every `polling.interval_ms`, 500 by default), so several ticks in a row can see
the same reading.

## Step 1: read, compute, write

Read what you need, compute a decision, then write it:

```xml
<root BTCPP_format="4">
  <BehaviorTree ID="EveryTick">
    <Sequence>
      <Fallback name="Decide">
        <Sequence name="FromReading">
          <CheckQuality device_handle="sim0/tempctl0" signal_id="tc1_temp"/>
          <ReadSignal device_handle="sim0/tempctl0" signal_id="tc1_temp" value="{temp}"/>
          <GetParameter param="temp_setpoint" value="{target}"/>
          <Script code="heat := target > temp"/>
        </Sequence>
        <Script name="NoReading" code="heat := false"/>
      </Fallback>

      <BuildArgsJson arg1_name="relay_index" arg1_type="int64" arg1_num="1"
                     arg2_name="state" arg2_bool="{heat}" json="{relay_args}"/>
      <CallDevice device_handle="sim0/tempctl0" function_name="set_relay" args="{relay_args}"/>
    </Sequence>
  </BehaviorTree>
</root>
```

A `Sequence` runs its children until one fails. A `Fallback` runs them until one
succeeds. So `Decide` uses the reading if every step of `FromReading` works, and
otherwise decides that the heat is off. `{temp}` is an entry on the tree's
blackboard: one node writes it and later nodes read it. A script uses the name
without braces.

- **Decide on every path.** Without `NoReading`, a bad reading would end the tick
  before the write, and the relay would stay as it was. `ReadSignal` alone is not
  a check: it succeeds on a reading whose quality is `FAULT`.
- **`ReadSignal` gives a number.** A bool signal reads as 1.0 or 0.0, and a
  text signal such as `control_mode` fails the node. A signal whose provider gives
  it no [poll hint](providers.md#building-a-provider) is never read, so it fails too.
- **Set `arg1_type="int64"` for an integer argument.** Without it the number goes
  out as a double, and `set_relay` refuses it.
- **Literal arguments need the `json:` prefix**, as in
  `args='json:{"mode":"open"}'` below. Without it the tree is refused.
- **A failed `BuildArgsJson` sends nothing and is
  [not counted as a failed call](automation.md#custom-bt-nodes-runtime)**, so the
  output stays as it was and the mode stays `AUTO`. Give it values that every path
  sets, like `heat`.

**Expect** `relay1_state` to switch on and off with `tc1_temp` close to 30, and ten `Call succeeded` lines a second in the log.

### When the provider is gone

A provider that dies leaves its last reading behind, still marked `OK`, so
`CheckQuality` does not notice. One that hangs does too, for a `timeout_ms` or two:
then the reading is gone, and the log says `Signal not found`. The write notices
both: it fails, and [three failures in a row](automation.md#failed-calls)
(`max_consecutive_call_failures`) put the runtime in `FAULT`. The fault hook cannot
reach that device either. Only the device's own watchdog, or cutting its power,
turns the heat off then.

**A provider that hangs while the heat is on leaves it on.** `FAULT` comes only
after about 15 s with the default `timeout_ms` of 5000, as the runtime gives a
provider up after three requests in a row without an answer. Nothing regulates in
that time. Choose `timeout_ms` for how long your machine can wait.

## Step 2: gate the write

Step 1 makes ten calls a second, nearly all of them to say the same thing.
`EmitOnChangeOrInterval` says when a write is due:

```xml
<root BTCPP_format="4">
  <BehaviorTree ID="Gated">
    <Sequence>
      <Fallback name="Decide">
        <Sequence name="FromReading">
          <CheckQuality device_handle="sim0/tempctl0" signal_id="tc1_temp"/>
          <ReadSignal device_handle="sim0/tempctl0" signal_id="tc1_temp" value="{temp}"/>
          <GetParameter param="temp_setpoint" value="{target}"/>
          <Script code="heat := target > temp"/>
        </Sequence>
        <Script name="NoReading" code="heat := false"/>
      </Fallback>

      <BuildArgsJson arg1_name="relay_index" arg1_type="int64" arg1_num="1"
                     arg2_name="state" arg2_bool="{heat}" json="{relay_args}"/>
      <EmitOnChangeOrInterval key="{relay_args}" keepalive_s="5" min_spacing_ms="1000"
                              sent="{sent}" emit="{due}" reason="{why}"/>
      <ForceSuccess _skipIf="!due">
        <Sequence name="Write">
          <CallDevice device_handle="sim0/tempctl0" function_name="set_mode"
                      args='json:{"mode":"open"}'/>
          <CallDevice device_handle="sim0/tempctl0" function_name="set_relay"
                      args="{relay_args}" reason="{why}" success="{sent}"/>
        </Sequence>
      </ForceSuccess>
    </Sequence>
  </BehaviorTree>
</root>
```

The pattern is now read, compute, gate, write.

- **`_skipIf="!due"`** skips the node and everything in it on a tick with nothing
  to send, and the `Sequence` around it goes on. BehaviorTree.CPP alone ignores a
  misspelt `_skipif` and would write on every tick; the runtime
  [refuses the tree](automation.md#underscore-attributes).
- **`ForceSuccess`** keeps a failed write from failing the rest of the tick. It
  matters in step 4, where a second write follows. The failure still counts
  towards `FAULT`.
- **`sent`** tells the gate whether the write worked. A failed one is sent again
  after a second. `Write` makes two calls, because `set_relay` works only in open
  mode. A `Sequence` stops at the first call that fails, so `sent` is wired to the
  last one.
- **`keepalive_s="5"`** is how this tree notices a lost provider. With `0`, a tree
  with nothing new to send never makes the call that fails. The repeat has a
  price: the device must not mind it, and it undoes what someone else set.
- **With a `restart_policy`, this tree turns the heat on again after the provider
  restarts, without asking anyone.** Step 1 writes on every tick, so it is
  usually in `FAULT` before the provider is back. A gated tree writes too seldom
  for that.
  This config has no `restart_policy`, so here a lost provider ends in `FAULT` and
  an operator starts again.
- **`min_spacing_ms="1000"`** spares the relay when the reading jitters around the
  target. It holds back every change, so turning the heat off can also wait up to
  a second.

**Expect** at most one write a second, and `tc1_temp` to go several degrees over 30,
because the simulator heats fast and a write can wait. The log gives each write's reason, such as `(reason=changed)` or `(reason=keepalive)`. Nothing shows a
blackboard value, so that line and the device's own signals are how you see what the
tree decided.

## Step 3: remember between ticks

The relay still switches each time the reading crosses the target. A real
thermostat waits until the temperature is some way below the target, and then
heats until it is some way above. For that it has to know whether it is heating
now:

```xml
<root BTCPP_format="4">
  <BehaviorTree ID="Deadband">
    <Sequence>
      <RunOnce>
        <Script name="Start" code="heat := false"/>
      </RunOnce>
      <Fallback name="Decide">
        <Sequence name="FromReading">
          <CheckQuality device_handle="sim0/tempctl0" signal_id="tc1_temp"/>
          <ReadSignal device_handle="sim0/tempctl0" signal_id="tc1_temp" value="{temp}"/>
          <GetParameter param="temp_setpoint" value="{target}"/>
          <Script code="heat := target - temp > (heat ? -3 : 3)"/>
        </Sequence>
        <Script name="NoReading" code="heat := false"/>
      </Fallback>

      <BuildArgsJson arg1_name="relay_index" arg1_type="int64" arg1_num="1"
                     arg2_name="state" arg2_bool="{heat}" json="{relay_args}"/>
      <EmitOnChangeOrInterval key="{relay_args}" keepalive_s="5" min_spacing_ms="1000"
                              sent="{sent}" emit="{due}" reason="{why}"/>
      <ForceSuccess _skipIf="!due">
        <Sequence name="Write">
          <CallDevice device_handle="sim0/tempctl0" function_name="set_mode"
                      args='json:{"mode":"open"}'/>
          <CallDevice device_handle="sim0/tempctl0" function_name="set_relay"
                      args="{relay_args}" reason="{why}" success="{sent}"/>
        </Sequence>
      </ForceSuccess>
    </Sequence>
  </BehaviorTree>
</root>
```

The script turns the heat on when the reading is more than 3 °C below the target,
and keeps it on until the reading is 3 °C above. **Expect** fewer writes, and a swing
to both sides of 30.

**Set a value before a script reads it.** `Start` gives `heat` its first value.
Without it the tree still passes `--check-config`, because the check looks for a
name that something in the tree sets and does
[not follow the order](automation.md#scripts-and-conditions). The first tick then
reads an empty entry, and that puts the runtime in `FAULT`.

`RunOnce` runs its child on the first tick and is skipped after that, until the
next [run](#what-a-new-auto-run-resets).

## Step 4: split it into SubTrees

One relay is slow when the target is far away, and this device has two. A second
gate and a second write in the same `Sequence` would work, with a second name for
every entry. A `SubTree` is a tree you use as a node, with its own blackboard, so
the same names can be used twice:

```xml
<root BTCPP_format="4" main_tree_to_execute="TwoRelays">
  <BehaviorTree ID="TwoRelays">
    <Sequence>
      <SubTree ID="Decide" heat="{heat}" boost="{boost}"/>
      <SubTree ID="SwitchRelay" relay="1" on="{heat}"/>
      <SubTree ID="SwitchRelay" relay="2" on="{boost}"/>
    </Sequence>
  </BehaviorTree>

  <BehaviorTree ID="Decide">
    <Sequence>
      <RunOnce>
        <Script name="Start" code="heat := false; boost := false"/>
      </RunOnce>
      <Fallback>
        <Sequence name="FromReading">
          <CheckQuality device_handle="sim0/tempctl0" signal_id="tc1_temp"/>
          <ReadSignal device_handle="sim0/tempctl0" signal_id="tc1_temp" value="{temp}"/>
          <GetParameter param="temp_setpoint" value="{target}"/>
          <Script code="heat := target - temp > (heat ? -3 : 3); boost := target - temp > (boost ? 5 : 15)"/>
        </Sequence>
        <Script name="NoReading" code="heat := false; boost := false"/>
      </Fallback>
    </Sequence>
  </BehaviorTree>

  <BehaviorTree ID="SwitchRelay">
    <Sequence>
      <BuildArgsJson arg1_name="relay_index" arg1_type="int64" arg1_num="{relay}"
                     arg2_name="state" arg2_bool="{on}" json="{relay_args}"/>
      <EmitOnChangeOrInterval key="{relay_args}" keepalive_s="5" min_spacing_ms="1000"
                              sent="{sent}" emit="{due}" reason="{why}"/>
      <ForceSuccess _skipIf="!due">
        <Sequence name="Write">
          <CallDevice device_handle="sim0/tempctl0" function_name="set_mode"
                      args='json:{"mode":"open"}'/>
          <CallDevice device_handle="sim0/tempctl0" function_name="set_relay"
                      args="{relay_args}" reason="{why}" success="{sent}"/>
        </Sequence>
      </ForceSuccess>
    </Sequence>
  </BehaviorTree>
</root>
```

The main tree now says what the machine does in three lines. Relay 2 comes on more
than 15 °C below the target and goes off 5 °C below it. **Expect** relay 1 alone at
30, and both relays when you ask for 60.

- **Name the main tree** with `main_tree_to_execute`. A file with several trees is
  refused without it.
- **Wire every value that crosses the border.** `heat="{heat}"` ties the
  SubTree's `heat` to the main tree's. Leave it out and `Decide` still works, on
  a `heat` of its own. `SwitchRelay` then has no value to send: `BuildArgsJson`
  fails on every tick, nothing is written, and the mode stays `AUTO`.
- **Give each output its own `CallDevice`.** Here each use of `SwitchRelay` has one.
  [Failures in a row are counted](automation.md#failed-calls) by device and function,
  and by node. Both relays share the function `set_relay`, so a write that works for
  relay 2 sets the first count back to zero, also when relay 1 is always refused. The
  count of relay 1's own node goes on, and reaches `FAULT` after three. One node that
  wrote both relays in turn would never get there.

## What is checked, and when

| When | What is refused |
| --- | --- |
| `--check-config`, and again at start before any provider runs | XML or a script that does not parse, an unknown node or port, two ports of different types on one entry, an unknown `_` attribute, literal `args` that are not `json:{...}`, a name in a script or condition that nothing sets, a `sent` that nothing writes, a literal `param` the config does not declare or of the wrong type, a literal `device_handle` whose provider the config does not have |
| At start, once the providers have reported | nothing, but the log and `preflight` in `GET /v0/automation/status` list each device, signal or function named in the tree that the machine does not have, each signal the runtime does not poll, each function not allowed in `AUTO`, and literal `args` that do not fit what the function declares |
| Going to `AUTO` | a config with outputs and no hook for `AUTO` to `FAULT` |
| Only in `AUTO`, when the node ticks | what the row for the start lists, a name or argument that comes from the blackboard and is wrong, a value that only the device refuses, a missing name, a signal that is text, a script that reads a name before it is set, a script that puts a value of the wrong type in a port's entry, a value a SubTree was not given |

[Troubleshooting](automation.md#troubleshooting) has the full list for the first
row.

After each start, look at `preflight`. For the trees on this page `finding_count` is
0, but `not_checked` is not: the arguments of `set_relay` come from `BuildArgsJson`
through the blackboard, so a mistake in them shows only in `AUTO`. That is why a tree
that checks clean still needs a run on the simulator. In the last row:

- a `CallDevice` that fails three times in a row, whatever other nodes do, or a
  script that cannot run, ends in `FAULT`;
- any other node only fails, and the mode stays `AUTO`. If that fails the whole tree,
  `GET /v0/automation/status` gives `execution_status: blocked` after about a second.

**`execution_status: running` does not mean that the tree works.** With a misspelt
`signal_id`, `Decide` falls back to no heat, as it should: the status is `running` and
`call_failures` is empty. Only `preflight` and the log say `Signal not found`.
`ForceSuccess` hides a failed write in the same way, but that one is in
`call_failures`. Read the log of a new tree's first run.

## What a new AUTO run resets

[Each entry to `AUTO`](automation.md#runtime-modes) starts a new run from a fresh
tree. For the tree above:

- `heat` and every other blackboard entry is gone, and `Start` runs again;
- both gates send on the first tick;
- the count of failed calls starts at zero.

`temp_setpoint` is not reset: a parameter keeps the operator's value until the
runtime restarts. Neither is the device, which is why the `from: MANUAL` hook puts
it in a known state.

A change to the tree file needs a restart of the runtime: a new `AUTO` run does not
read it again. Turn the heat off
[before you stop it](#stopping-the-runtime-does-not-turn-the-heat-off).

## Next

- [`temperature-ramp.xml`](https://github.com/anolishq/anolis/blob/main/examples/automation/temperature-ramp.xml)
  does the same job with the device's own closed loop, and limits how fast the
  request climbs.
- [Custom BT nodes](automation.md#custom-bt-nodes-runtime) covers timed pulses,
  operator requests and gates that drive several calls.
- [BehaviorTree.CPP](https://www.behaviortree.dev/) documents the control nodes
  and the script language.
