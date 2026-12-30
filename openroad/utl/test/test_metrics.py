import json

import helpers
import utl


def expect_error(code, fn):
    try:
        fn()
    except RuntimeError as exc:
        assert str(exc) == code, f"Expected error {code}, got: {exc}"
        return
    raise AssertionError(f"Expected error {code}, but succeeded")


metrics_file = helpers.make_result_file("metrics.json")

utl.open_metrics(metrics_file)

utl.metric_integer("integer0", -1)
utl.metric_integer("integer1", 0)
utl.metric_integer("integer2", 1)
utl.metric_integer("integer3", 2307209767)

utl.metric_float("float0", 0)
utl.metric_float("float1", 1e3)
utl.metric_float("float2", 1e39)
utl.metric_float("float3", float("nan"))
utl.metric_float("float4", float("inf"))
utl.metric_float("float5", float("-inf"))

utl.metric("string0", "")
utl.metric("string1", "one")
escaped_val = 'say "hi" \\ line1\n\tindented'
escaped_key = 'key"with\\quotes'
utl.metric("string_escaped", escaped_val)
utl.metric_integer(escaped_key, 7)

utl.set_metrics_stage("stage1__{}")
utl.metric_integer("stage_int", 42)
utl.metric_float("stage_float", 2.5)
utl.metric("stage_str", "in_stage1")

assert utl.has_metric("stage_int")
assert utl.has_metric("integer0")
assert not utl.has_metric("no_such_metric")
assert utl.get_metric_integer("stage_int") == 42
assert utl.get_metric_float("stage_float") == 2.5
assert utl.get_metric_string("stage_str") == "in_stage1"

utl.push_metrics_stage("stage2__{}")
utl.metric_integer("nested", 99)
assert utl.get_metric_integer("nested") == 99
assert utl.pop_metrics_stage() == "stage2__{}"
assert utl.get_metric_integer("stage_int") == 42

utl.clear_metrics_stage()
assert utl.pop_metrics_stage() == ""

assert utl.get_metric_integer("stage1__stage_int") == 42
assert utl.get_metric_integer("stage2__nested") == 99
assert utl.get_metric_integer("integer3") == 2307209767
assert utl.get_metric_string("string1") == "one"
assert utl.get_metric_string("string_escaped") == escaped_val

utl.add_metrics_policy("policy_first", "keep_first", False)
utl.add_metrics_policy("policy_last__.*", "KeepLast", True)
utl.add_metrics_policy("policy_drop__.*", "remove", True)
utl.metric_integer("policy_first", 10)
utl.metric_integer("policy_first", 20)
utl.metric_integer("policy_last__a", 1)
utl.metric_integer("policy_last__b", 2)
utl.metric_integer("policy_drop__x", 99)

assert utl.get_metric_integer("policy_first") == 10
assert utl.get_metric_integer("policy_last__b") == 2
assert not utl.has_metric("policy_last__a")
assert not utl.has_metric("policy_drop__x")

utl.report_metrics("stage1__*")
utl.report_metrics("integer*")
utl.report_metrics()

utl.close_metrics(metrics_file)
helpers.diff_files("metrics.jsonok", metrics_file)

# Verify the written JSON is strict RFC 8259 JSON and round-trips escaped keys/values.
with open(metrics_file, encoding="utf-8") as f:
    parsed = json.load(
        f,
        parse_constant=lambda c: (_ for _ in ()).throw(
            ValueError(f"Non-standard JSON constant: {c}")
        ),
    )
assert parsed["string_escaped"] == escaped_val
assert parsed[escaped_key] == 7
assert parsed["float3"] == "NaN"
assert parsed["float4"] == "Infinity"
assert parsed["float5"] == "-Infinity"

assert utl.get_metric_float("integer0") == -1.0
assert utl.get_metric_string("integer2") == "1"
assert utl.get_metric_string("float1") == "1000.000000"

expect_error("UTL-0206", lambda: utl.get_metric_integer("string1"))
expect_error("UTL-0206", lambda: utl.get_metric_integer("float1"))
expect_error("UTL-0206", lambda: utl.get_metric_float("string1"))
expect_error("UTL-0207", lambda: utl.get_metric_integer("no_such_metric"))
expect_error("UTL-0208", lambda: utl.set_metrics_stage("bad_{"))
expect_error("UTL-0209", lambda: utl.push_metrics_stage("no_placeholder"))
expect_error("UTL-0210", lambda: utl.metric("", "val"))
expect_error("UTL-0211", lambda: utl.open_metrics(""))
expect_error("UTL-0212", lambda: utl.metric_float("bad_float", "1.5abc"))
expect_error("UTL-0212", lambda: utl.metric_float("bad_float", "not_a_number"))
expect_error("UTL-0214", lambda: utl.add_metrics_policy("k", "invalid_policy", False))
expect_error("UTL-0215", lambda: utl.add_metrics_policy("", "remove", False))
expect_error("UTL-0216", lambda: utl.add_metrics_policy("[unclosed", "remove", True))
expect_error("UTL-0207", lambda: utl.get_metric_integer("policy_last__a"))
expect_error("UTL-0207", lambda: utl.get_metric_integer("policy_drop__x"))
expect_error("UTL-0011", lambda: utl.close_metrics("not_open.json"))

# Verify None inputs through Python SWIG bindings fail cleanly without crashing.
logger = utl.Logger.defaultLogger()
logger.redirectStringBegin()
expect_error("UTL-0213", lambda: utl.metric("null_val", None))
expect_error("UTL-0210", lambda: utl.metric(None, "val"))
expect_error("UTL-0211", lambda: utl.open_metrics(None))
expect_error("UTL-0209", lambda: utl.set_metrics_stage(None))
expect_error("UTL-0207", lambda: utl.get_metric_string(None))
assert not utl.has_metric(None)
expect_error("UTL-0215", lambda: utl.add_metrics_policy(None, "remove", False))
expect_error("UTL-0214", lambda: utl.add_metrics_policy("k", None, False))
utl.report_metrics(None)
logger.redirectStringEnd()

utl.metric_float("float6", float("-inf"))
