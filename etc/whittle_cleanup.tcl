# Remove unused masters from WHITTLE_DB_INPUT -> WHITTLE_DB_OUTPUT (optional WHITTLE_DEF_OUTPUT).
# Prints "REMOVED <n>".

read_db $env(WHITTLE_DB_INPUT)

set removed [[ord::get_db] removeUnusedMasters]
puts "REMOVED $removed"

write_db $env(WHITTLE_DB_OUTPUT)

if { [info exists env(WHITTLE_DEF_OUTPUT)] } {
  odb::write_def [ord::get_db_block] $env(WHITTLE_DEF_OUTPUT)
}

exit
