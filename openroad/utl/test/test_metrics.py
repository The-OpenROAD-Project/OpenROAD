import utl
import helpers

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
utl.metric_float("float6", 3382067.81)
utl.metric_float("float7", 9.91616e-06)
utl.metric_float("float8", 0.1234567890123456)

utl.metric("string0", "")
utl.metric("string1", "one")

utl.close_metrics(metrics_file)
helpers.diff_files("metrics.jsonok", metrics_file)


utl.metric_float("float6", float("-inf"))
