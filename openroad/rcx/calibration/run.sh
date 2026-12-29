rm -rf work
mkdir -p data
mkdir -p work 
cd work

ln -s ../../../../bazel-bin/openroad/openroad

# Generate pattern layout for capacitance/resistance extraction.
./openroad ../script/generate_patterns.tcl

# Run the reference extractor in ./EXT before generating the RC table.
cd ./EXT
# Insert the reference extractor command here. Write its parasitics output to ./EXT.
cd ..

./openroad ../script/generate_rules.tcl
./openroad ../script/ext_patterns.tcl
