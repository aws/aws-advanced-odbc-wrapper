set pagination off
set confirm off
set style enabled off

handle SIGSEGV stop print nopass
# Toxiproxy cuts connections in the failover tests, so socket writes can raise SIGPIPE.
# Hand it to the program as it would be outside gdb, instead of stopping the test run.
handle SIGPIPE nostop noprint pass

catch signal SIGSEGV
commands
  silent
  echo "\n* Segmentation fault detected *\n"
  thread
  thread apply all bt
  quit 1
end

run

# $_exitcode is only set when the program exits normally. Otherwise the check below errors,
# both quits are skipped and gdb exits 0, so a test run that never finished would pass.
if $_isvoid($_exitcode)
  if !$_isvoid($_exitsignal)
    echo "\n* Test program was killed by a signal *\n"
    quit 1
  end
  echo "\n* Test program stopped without exiting *\n"
  thread apply all bt
  quit 1
end

if $_exitcode == 0
  quit 0
else
  quit 1
end
