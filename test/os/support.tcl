# support.tcl: shared helpers for the rgdb OS/VFS Tcl test suite.
#
# All test state stays inside test/os:
#   - rgdb_tcl.dll (the native os.h bridge) is loaded from this directory
#   - per-test scratch directories live under tmp/
#   - child-process helpers use twapi::create_process / end_process / wait_on_handle
#
# Every test uses symbolic OS_* names from the ::os namespace.  os_call and
# os_outcome turn the bridge's Tcl errors back into those symbolic names.

if {[info exists ::vfstest_support_loaded]} {
    return
}
set ::vfstest_support_loaded 1

package require tcltest
package require twapi
namespace import -force ::tcltest::*

set ::vfstest_dir [file dirname [file normalize [info script]]]
cd $::vfstest_dir

if {[llength [info commands os_default_vfs]] == 0} {
    set ::vfstest_dll [file join $::vfstest_dir rgdb_tcl.dll]
    if {![file exists $::vfstest_dll]} {
        error "missing $::vfstest_dll - build the rgdb_tcl extension into test/os"
    }
    load $::vfstest_dll
}

namespace eval ::vfstest {
    variable dir ""
    variable handles {}
    variable default_vfs ""
    variable children [dict create]
}

# --- scratch directories and handles --------------------------------------

proc begin_test {name} {
    variable ::vfstest::dir
    variable ::vfstest::handles
    set ::vfstest::dir [string map {. _ - _ : _ / _ \\ _ " " _} "tmp/$name"]
    set ::vfstest::handles {}
    file delete -force -- $::vfstest::dir
    file mkdir $::vfstest::dir
    return $::vfstest::dir
}

proc end_test {} {
    variable ::vfstest::dir
    variable ::vfstest::handles
    foreach h $::vfstest::handles {
        catch {os_free_file $h}
    }
    set ::vfstest::handles {}
    cleanup_children
    if {$::vfstest::dir ne ""} {
        catch {file delete -force -- $::vfstest::dir}
        set ::vfstest::dir ""
    }
}

proc default_vfs {} {
    variable ::vfstest::default_vfs
    if {$::vfstest::default_vfs eq ""} {
        set ::vfstest::default_vfs [os_default_vfs]
    }
    return $::vfstest::default_vfs
}

proc alloc_handle {} {
    set f [os_alloc_file [default_vfs]]
    lappend ::vfstest::handles $f
    return $f
}

proc os_flags {args} {
    set value 0
    foreach name $args {
        set var "::os::$name"
        if {![info exists $var]} {
            error "unknown os constant: $name"
        }
        set value [expr {$value | [set $var]}]
    }
    return $value
}

proc open_tracked {path flags} {
    set f [alloc_handle]
    os_open [default_vfs] $path $f $flags
    return $f
}

proc open_ro {path} {
    return [open_tracked $path [os_flags OS_OPEN_READONLY]]
}

proc open_rw {path} {
    return [open_tracked $path [os_flags OS_OPEN_READWRITE]]
}

proc create_rw {path} {
    return [open_tracked $path [os_flags OS_OPEN_CREATE OS_OPEN_READWRITE]]
}

# Create (or replace) a small file through the VFS and close it again.
proc make_file {path {data ""}} {
    file delete -force -- $path
    set f [create_rw $path]
    write $f $data 0
    os_close $f
    return $path
}

# --- symbolic results ------------------------------------------------------

# Run a VFS call that returns a status code.  Success becomes OS_OK; an OS
# error becomes its symbolic name.  Non-OS bridge errors stay visible.
proc os_call {script} {
    if {![catch {uplevel 1 $script} msg opts]} {
        return OS_OK
    }
    return [error_symbol $opts $msg]
}

proc os_outcome {script} {
    if {![catch {uplevel 1 $script} msg opts]} {
        return OK
    }
    return [error_symbol $opts $msg]
}

proc error_symbol {opts msg} {
    set ec [dict get $opts -errorcode]
    if {[lindex $ec 0] eq "RGDB" && [string match OS_* [lindex $ec 1]]} {
        return [lindex $ec 1]
    }
    if {[lindex $ec 0] eq "RGDB"} {
        return [lindex $ec 1]
    }
    return "UNEXPECTED: $msg"
}

# --- readable assertions ---------------------------------------------------

# Tests end with `ok` after a sequence of checks.
proc ok {} {
    return ok
}

proc check_equal {what actual expected} {
    if {$actual ne $expected} {
        error "$what: got '$actual', expected '$expected'"
    }
}

proc check_in {what actual allowed} {
    if {$actual ni $allowed} {
        error "$what: got '$actual', expected one of {$allowed}"
    }
}

proc check_true {what condition} {
    if {![uplevel 1 [list expr $condition]]} {
        error "$what: condition is false: $condition"
    }
}

# --- child processes (twapi) ----------------------------------------------

proc quote_cmdline_arg {arg} {
    return "\"[string map [list "\"" "\\\""] $arg]\""
}

proc spawn_process {exe args} {
    set parts [list [quote_cmdline_arg [file nativename $exe]]]
    foreach arg $args {
        lappend parts [quote_cmdline_arg $arg]
    }
    set cmdline [join $parts " "]
    lassign [twapi::create_process $exe -cmdline $cmdline \
                 -startdir $::vfstest_dir -returnhandles 1] pid tid ph th
    twapi::close_handle $th
    dict set ::vfstest::children $pid $ph
    return $pid
}

proc spawn_tcl_child {args} {
    set script [file join $::vfstest_dir lock_child.tcl]
    return [spawn_process [info nameofexecutable] $script {*}$args]
}

proc wait_for_file {path {timeout_ms 10000}} {
    set deadline [expr {[clock milliseconds] + $timeout_ms}]
    while {[clock milliseconds] < $deadline} {
        if {[file exists $path]} {
            return
        }
        after 10
    }
    error "timed out waiting for $path"
}

proc wait_child_exit {pid {timeout_ms 10000}} {
    set ph [dict get $::vfstest::children $pid]
    set status [twapi::wait_on_handle $ph -wait $timeout_ms]
    if {$status ne "signalled"} {
        catch {twapi::end_process $pid -force -wait 2000}
        error "child process $pid did not exit within $timeout_ms ms"
    }
    set code [twapi::get_process_exit_code $ph]
    twapi::close_handle $ph
    dict unset ::vfstest::children $pid
    return $code
}

proc kill_child {pid} {
    set ph [dict get $::vfstest::children $pid]
    if {[twapi::process_exists $pid]} {
        if {![twapi::end_process $pid -force -wait 5000]} {
            error "failed to kill child process $pid"
        }
    }
    set status [twapi::wait_on_handle $ph -wait 5000]
    if {$status ne "signalled"} {
        error "killed child process $pid still does not signal"
    }
    twapi::close_handle $ph
    dict unset ::vfstest::children $pid
}

proc cleanup_children {} {
    dict for {pid ph} $::vfstest::children {
        catch {twapi::end_process $pid -force -wait 2000}
        catch {twapi::close_handle $ph}
    }
    set ::vfstest::children [dict create]
}

# --- lock_child.tcl protocol ----------------------------------------------

proc spawn_lock_child {dir mode lock_file levels} {
    set ready [file join $dir lock.ready]
    set stop [file join $dir lock.stop]
    set result [file join $dir lock.result]
    file delete -force -- $ready $stop $result
    set pid [spawn_tcl_child $mode $lock_file $ready $stop $result {*}$levels]
    return [dict create pid $pid ready $ready stop $stop result $result]
}

proc wait_lock_ready {child} {
    wait_for_file [dict get $child ready]
}

proc stop_lock_child {child} {
    close [open [dict get $child stop] w]
    return [wait_child_exit [dict get $child pid]]
}

proc read_lock_result {child} {
    wait_for_file [dict get $child result]
    set chan [open [dict get $child result] r]
    set content [read $chan]
    close $chan
    set result [dict create]
    foreach line [split [string trim $content] \n] {
        if {$line eq ""} continue
        lassign [split $line =] key value
        dict set result $key $value
    }
    return $result
}

# Run a child that tries the given lock levels on a fresh handle and reports
# the symbolic result for each level until the first failure.
proc run_lock_probe {dir lock_file levels} {
    set child [spawn_lock_child $dir try $lock_file $levels]
    set code [wait_child_exit [dict get $child pid]]
    if {$code != 0} {
        error "lock probe child exited with $code"
    }
    return [read_lock_result $child]
}

# --- external byte-range lock (PowerShell/.NET FileStream.Lock) ----------

proc spawn_external_lock {dir lock_file offset} {
    set ps_script [file join $dir external_lock.ps1]
    set ready [file join $dir ps.ready]
    set stop [file join $dir ps.stop]
    file delete -force -- $ps_script $ready $stop
    set chan [open $ps_script w]
    puts $chan {param([string]$Path, [long]$Offset, [int]$Length, [string]$Ready, [string]$Stop)
$fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::OpenOrCreate, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::ReadWrite)
$fs.Lock($Offset, $Length)
Set-Content -Path $Ready -Value 'ready'
while (-not (Test-Path $Stop)) { Start-Sleep -Milliseconds 20 }
$fs.Unlock($Offset, $Length)
$fs.Close()
}
    close $chan
    set powershell [lindex [auto_execok powershell.exe] 0]
    set pid [spawn_process $powershell -NoProfile -ExecutionPolicy Bypass \
                 -File $ps_script $lock_file [expr {$offset}] 1 $ready $stop]
    set child [dict create pid $pid ready $ready stop $stop]
    wait_for_file $ready
    return $child
}

proc stop_external_lock {child} {
    close [open [dict get $child stop] w]
    return [wait_child_exit [dict get $child pid]]
}

# --- constraints -----------------------------------------------------------

proc detect_dir_link {} {
    set root [file join $::vfstest_dir tmp __link_probe]
    catch {file delete -force -- $root}
    file mkdir [file join $root target]
    set ok [expr {![catch {
        file link -symbolic [file join $root link] [file nativename [file join $root target]]
    }]}]
    catch {file delete -force -- [file join $root link]}
    catch {file delete -force -- $root}
    return $ok
}

::tcltest::testConstraint dirLink [detect_dir_link]
::tcltest::testConstraint powershell [expr {[llength [auto_execok powershell.exe]] > 0}]
