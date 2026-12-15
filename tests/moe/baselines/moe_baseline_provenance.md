# moe.json — what was last changed

## Update: physical digest and the `two_layers` steps hash

Two expectations were re-recorded. Both already differed on the unmodified
published release (`917725a`); no change in this branch causes them.

| field | before | after |
|---|---|---|
| `inputs.physical_digest` | `4e42c2cc48f65eba` | `60dc0050d96edde3` |
| `two_layers.steps_csv_sha256` | `63609621…a8fa` | `b1b42bfb…adf8` |

**Physical digest.** The SSD configuration file is unchanged. The digest hashes
every device parameter the simulator serializes, defaults included, so it moves
whenever a parameter is added or its serialization changes, even for an
unchanged file. `kvgen.json` and `kvsession.json` record the same value for the
same frozen reference device. Copies of the digest inside the stand-in result
documents of `tests/moe/test_runner_execution.py`,
`tests/kv/test_fast_gate_execution.py` and `tests/kv/test_full_runner_execution.py`
were updated with it; the deliberately wrong digest those tests use
(`ffffffffffffffff`) is unchanged.

**`two_layers` steps hash.** The case is one prefill step with 12 expert loads.
The release writes `0,prefill,0,2,1,94576710,94576709,12,59268708`. Only the hash
of the earlier file was recorded, not the file, so the earlier row cannot be
compared field by field. What was checked:

- With `Host_Completion_Check_Delay` 0 the step is 36 µs shorter (12 loads ×
  3 µs) and the hash still differs.
- Making write staging free changes nothing: the case only reads.
- The inputs are unchanged (configuration, trace and workload identity match).

So the earlier value comes from simulator timing on the commit it was recorded
on, which is not in the published history, and the exact change cannot be
identified. Every other MoE expectation still matches.
