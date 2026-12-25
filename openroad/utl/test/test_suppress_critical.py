import utl

# A critical message ends the run, so suppression does not hide it.
utl.suppress_message(utl.GRT, 206)

utl.critical(utl.GRT, 206, "anything goes")
