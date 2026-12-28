# The gpl Python bindings carry PlaceOptions into the placer and its results
# back. Placement behavior is covered by the C++ tests.
from openroad import Tech
import gpl
import helpers

helpers.if_bazel_change_working_dir_to("/_main/openroad/gpl/test/")

tech = Tech()
tech.readLiberty("./library/nangate45/NangateOpenCellLibrary_typical.lib")
tech.readLef("./nangate45.lef")
design = helpers.make_design(tech)
design.readDef("simple01-td.def")
design.evalTclString("create_clock -name core_clock -period 2 clk")
design.evalTclString("set_wire_rc -signal -layer metal3")
design.evalTclString("set_wire_rc -clock -layer metal5")
block = design.getBlock()
replace = design.getReplace()

# A scalar option stops the run at its iteration limit.
options = helpers.PlaceOptions()
options.nesterovPlaceMaxIter = 5
result = replace.doPlace(1, options)
assert result.stop == gpl.PlaceStop_kIterationLimit, result.stop
assert result.final_iteration == 5, result.final_iteration
assert [it.iteration for it in result.trace] == list(range(5))

# A vector option reaches the placer: nets are reweighted once per overflow.
# The placer keeps its state between runs until reset, as global_placement
# does before each run.
replace.reset()
options = helpers.PlaceOptions()
options.timingDrivenMode = True
options.timingNetWeightOverflows.clear()
for overflow in [80, 50, 20]:
    options.timingNetWeightOverflows.push_back(overflow)
assert list(options.timingNetWeightOverflows) == [80, 50, 20]
options.padLeft = 1
options.padRight = 1
options.density = 0.8
log_file = helpers.make_result_file("python_bindings.log")
design.evalTclString(f"utl::redirectFileBegin {log_file}")
result = replace.doPlace(1, options)
design.evalTclString("utl::redirectFileEnd")
with open(log_file) as f:
    log = f.read()
assert "Timing-driven iteration 3/3" in log, log
assert result.stop == gpl.PlaceStop_kConverged, result.stop
assert result.overflow <= options.overflow, result.overflow
assert result.hpwl > 0

# With every cell placed, incremental placement has nothing to do.
replace.reset()
locations = {inst.getName(): inst.getLocation() for inst in block.getInsts()}
result = replace.doIncrementalPlace(1, helpers.PlaceOptions())
assert result.stop == gpl.PlaceStop_kNotRun, result.stop
for inst in block.getInsts():
    assert inst.getLocation() == locations[inst.getName()], inst.getName()
