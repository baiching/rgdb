# all.tcl: run the complete OS/VFS Tcl test suite from test/os.
#
#   tclsh all.tcl
#   tclsh all.tcl -file io.test
#   tclsh all.tcl -match io-1.*

package require tcltest

set here [file dirname [file normalize [info script]]]
cd $here
source [file join $here support.tcl]

::tcltest::configure -testdir $here -singleproc 1
eval ::tcltest::configure $argv

set failed [::tcltest::runAllTests]
# Remove the scratch root only if no failing test left anything behind.
catch {file delete -- tmp}
if {$failed} {
    exit 1
}
exit 0
