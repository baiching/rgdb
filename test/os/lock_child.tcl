# lock_child.tcl : helper process for cross-process locking tests.
#
# Usage:
#   tclsh lock_child.tcl hold <lock-file> <ready> <stop> <result> <level>...
#   tclsh lock_child.tcl try  <lock-file> <ready> <stop> <result> <level>...
#
# "hold" walks the lock ladder, reports the outcome in <result>, touches
# <ready>, and waits for <stop> (or for the parent to kill us) before
# unlocking.
#
# "try" opens a fresh handle, tries each level in order, records the symbolic
# result for every attempted level in <result>, and exits.
# --------

# read from the right, info gets file path of the Tcl script currently running
# file normalize converts it to an absolute path
# file dirname: strips off file name and keeps only folder path
set here [file dirname [file normalize [info script]]] 

# changes to target directory
cd $here
# file join safely combines the path($here) and rgdb_tcl.dll file
# load imports the compiled library into TCL
load [file join $here rgdb_tcl.dll]

# takes two inputs [opts, msg]
# opts: A Tcl dictionary containing detailed metadata about an error
# msg : The standard human-readable error message text.
proc error_symbol {opts msg} {
	# looks inside $opts for the key -errorcode and saves the value in [ec]
    set ec [dict get $opts -errorcode]
	
	# grabs first item in the error list and checks the string
	# second part checks if second index is not empty 
    if {[lindex $ec 0] eq "RGDB" && [lindex $ec 1] ne ""} {
        return [lindex $ec 1]
    }
	# if the error did not come from RGDB, it returns with standard msg
    return "UNEXPECTED: $msg"
}

# safely executes any block of code 
# and translates the outcome into a clean status string (OS_OK or an error code) 
proc os_call {script} {
	# uplevel 1 runs the $script, 1 ensures the variables are created and lives
	# after the scope ends
	# catch: acts as a try/catch block, return 0 on success and 1 on failure
	# it also saves the output/error into $msg and meta data into $opts
    if {![catch {uplevel 1 $script} msg opts]} {
        return OS_OK
    }
	
	# if catch caught an error it returns it
    return [error_symbol $opts $msg]
}

# ensures at least five commands are passed [mode, path, ready, stop, result] 
# if not, writes error code with instructions
if {[llength $argv] < 5} {
    puts stderr "usage: lock_child.tcl mode path ready stop result ?level...?"
    exit 2
}

# lassign: Unpacks and collects first 5 arguments into individual variables
lassign $argv mode path ready stop result
# collects remaining arguments from index 5 till the end
set levels [lrange $argv 5 end]

# OPENING FILES and ATTEMPING lock
# initialize vfs handle to v 
set v [os_default_vfs]
# alocates file handler to $f 
set f [os_alloc_file $v]
set lines {}

# it opens the file with READWRITE 
set open_code [os_call [list os_open $v $path $f $::os::OS_OPEN_READWRITE]]
# if it fails, it records in $line
if {$open_code ne "OS_OK"} {
    lappend lines "OPEN=$open_code"
} else {
    set ok 1
	# loops through every level
	# tries to lock $f
	# logs to $lines
	# if lock fails sets $ok to 0 and stops trying further locks
    foreach level $levels {
        set code [os_call [list lock $f $level]]
        lappend lines "$level=$code"
        if {$code ne "OS_OK"} {
            set ok 0
            break
        }
    }
}

# WRITING THE REPORT
# opens $result file path for writing
# writes every logged status to $lines
# closes the file so parent test runner can read
set chan [open $result w]
foreach line $lines {
    puts $chan $line
}
close $chan

# If the script was launched in "hold" mode and successfully acquired all locks
if {$open_code eq "OS_OK" && $mode eq "hold" && $ok} {
	#  Quickly creates an empty file at $ready and closes it
    close [open $ready w]
	# Enters a polling loop, sleeping for 20 milliseconds repeatedly
	# until the parent process creates the $stop file
    while {![file exists $stop]} {
        after 20
    }
	# Once the $stop file appears, it releases the lock (OS_LOCK_NONE)
    os_call [list unlock $f $::os::OS_LOCK_NONE]
}

# CLEANUP
catch {os_call [list os_close $f]}
catch {os_free_file $f}

if {$open_code ne "OS_OK" || ($mode eq "hold" && !$ok)} {
    exit 1
}
exit 0
