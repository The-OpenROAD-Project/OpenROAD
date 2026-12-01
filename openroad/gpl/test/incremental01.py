from openroad import Design, Tech
import helpers
import gpl

bazel_working_dir = "/_main/openroad/gpl/test/"
helpers.if_bazel_change_working_dir_to(bazel_working_dir)

tech = Tech()
tech.readLef("./nangate45.lef")
design = helpers.make_design(tech)
design.readDef("./incremental01.def")

options = gpl.PlaceOptions()
options.nesterov.init_density_penalty = 0.1
design.getReplace().doIncrementalPlace(1, options)

def_file = helpers.make_result_file("incremental01.def")
design.writeDef(def_file)
helpers.diff_files(def_file, "incremental01.defok")
