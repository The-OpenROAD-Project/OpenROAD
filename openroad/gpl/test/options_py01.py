# gpl.PlaceOptions built from keyword arguments and nested dicts places the
# design (see options02.tcl for the placement the switches give).
from openroad import Design, Tech
import helpers
import gpl

bazel_working_dir = "/_main/openroad/gpl/test/"
helpers.if_bazel_change_working_dir_to(bazel_working_dir)

tech = Tech()
tech.readLef("./nangate45.lef")
design = helpers.make_design(tech)
design.readDef("./gcd.def")

options = gpl.PlaceOptions(
    initial=dict(max_iter=0), nesterov=dict(init_density_penalty=0.01)
)
print(options)
print(options.to_dict(only_changed=True))
print(options.timing.repair_design)
design.getReplace().doPlace(1, options)

# Attributes, update() with a dotted key and a sub-struct edited in place
# build the same options.
same = gpl.PlaceOptions()
same.nesterov.init_density_penalty = 0.01
same.update({"initial.max_iter": 0})
assert same.to_dict() == options.to_dict()
timing = same.timing
timing.repair_design.slew_margin = 5
assert same.timing.repair_design.slew_margin == 5
print(same.to_dict(only_changed=True))
