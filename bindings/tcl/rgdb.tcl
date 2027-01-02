# rgdb.tcl - load the rgdb_tcl native extension and provide a CLI process bridge.
#
# Native os.h bridge commands:
#   os_default_vfs, os_alloc_file, os_free_file, os_open, os_close, os_read,
#   os_rename, remove, access, full_pathname, path_info, mkdir, rmdir,
#   sync_dir, sync_parent_dir, randomness, sleep, current_time_ms, write,
#   truncate, sync, file_size, file_info, lock, unlock, preallocate
# OS_* constants are available as variables in the ::os namespace.
#
# CLI process bridge commands:
#   cli_start cmd ?args...?          -> returns cli handle
#   cli_send handle data ?-hex?     -> writes to child stdin, returns byte count
#   cli_recv handle ?-count N? ?-timeout ms? ?-hex? -> reads child stdout
#   cli_close handle                -> closes process, returns exit code

if {[llength [info commands os_default_vfs]] == 0} {
    set _rgdb_tcl_dir [file dirname [file normalize [info script]]]
    set _rgdb_tcl_ext [info sharedlibextension]
    set _rgdb_tcl_candidates {}

    if {[info exists ::env(RGDB_TCL_LIB)] && $::env(RGDB_TCL_LIB) ne ""} {
        lappend _rgdb_tcl_candidates [file normalize $::env(RGDB_TCL_LIB)]
    }
    lappend _rgdb_tcl_candidates [file join $_rgdb_tcl_dir "rgdb_tcl$_rgdb_tcl_ext"]

    # Support sourcing directly from the source tree while building in out/build.
    set _rgdb_tcl_root [file dirname [file dirname $_rgdb_tcl_dir]]
    foreach _rgdb_tcl_build_dir [glob -nocomplain -directory [file join $_rgdb_tcl_root out build] *] {
        foreach _rgdb_tcl_suffix [list "" Debug Release RelWithDebInfo MinSizeRel] {
            lappend _rgdb_tcl_candidates [file join $_rgdb_tcl_build_dir bindings tcl \
                $_rgdb_tcl_suffix "rgdb_tcl$_rgdb_tcl_ext"]
        }
    }

    set _rgdb_tcl_loaded 0
    foreach _rgdb_tcl_candidate $_rgdb_tcl_candidates {
        if {[file exists $_rgdb_tcl_candidate]} {
            load $_rgdb_tcl_candidate
            set _rgdb_tcl_loaded 1
            break
        }
    }
    if {!$_rgdb_tcl_loaded} {
        error "rgdb.tcl: cannot find rgdb_tcl$_rgdb_tcl_ext (set RGDB_TCL_LIB or build with -DRGDB_BUILD_TCL=ON)"
    }
    unset -nocomplain _rgdb_tcl_dir _rgdb_tcl_ext _rgdb_tcl_candidates \
          _rgdb_tcl_root _rgdb_tcl_build_dir _rgdb_tcl_suffix \
          _rgdb_tcl_candidate _rgdb_tcl_loaded
}

namespace eval ::rgdb_tcl {
    variable cli_channels
    if {![info exists cli_channels]} {
        set cli_channels [dict create]
    }
    variable cli_next
    if {![info exists cli_next]} {
        set cli_next 1
    }
    variable wait_next
    if {![info exists wait_next]} {
        set wait_next 1
    }
}

proc ::rgdb_tcl::_get_cli_chan {handle} {
    variable cli_channels
    if {![dict exists $cli_channels $handle]} {
        return -code error -errorcode [list RGDB CLI_HANDLE] "invalid cli handle: $handle"
    }
    return [dict get $cli_channels $handle]
}

proc cli_start {cmd args} {
    variable ::rgdb_tcl::cli_channels
    variable ::rgdb_tcl::cli_next

    if {$cmd eq ""} {
        return -code error -errorcode [list RGDB CLI_USAGE] "cli_start: empty command"
    }

    set argv [list $cmd {*}$args]
    set pipe [list | {*}$argv]
    set chan [open $pipe r+]
    chan configure $chan -translation binary -buffering none

    set handle "cli$cli_next"
    incr ::rgdb_tcl::cli_next
    dict set ::rgdb_tcl::cli_channels $handle $chan
    return $handle
}

proc cli_send {handle data args} {
    set hex 0
    if {[llength $args] > 1} {
        return -code error -errorcode [list RGDB CLI_USAGE] \
            "usage: cli_send handle data ?-hex?"
    }
    if {[llength $args] == 1} {
        if {[lindex $args 0] ne "-hex"} {
            return -code error -errorcode [list RGDB CLI_USAGE] \
                "usage: cli_send handle data ?-hex?"
        }
        set hex 1
    }

    set chan [::rgdb_tcl::_get_cli_chan $handle]
    if {$hex} {
        if {([string length $data] % 2) || ![regexp {^[0-9A-Fa-f]*$} $data]} {
            return -code error -errorcode [list RGDB CLI_HEX] \
                "cli_send: invalid hex data"
        }
        set payload [binary format H* $data]
    } else {
        set payload $data
    }
    puts -nonewline $chan $payload
    flush $chan
    return [string length $payload]
}

proc ::rgdb_tcl::_read_with_timeout {chan count timeout} {
    variable wait_next

    set old_blocking [chan configure $chan -blocking]
    chan configure $chan -blocking 0
    set data ""
    set deadline [expr {[clock milliseconds] + $timeout}]

    try {
        while {1} {
            if {$count >= 0} {
                set remain [expr {$count - [string length $data]}]
                if {$remain <= 0} {
                    break
                }
                set chunk [read $chan $remain]
            } else {
                set chunk [read $chan]
            }
            append data $chunk

            if {[eof $chan]} {
                break
            }
            if {$count >= 0 && [string length $data] >= $count} {
                break
            }

            set now [clock milliseconds]
            if {$now >= $deadline} {
                break
            }

            set token "wait_[incr wait_next]"
            set ::rgdb_tcl::$token 0
            fileevent $chan readable [list set ::rgdb_tcl::$token 1]
            set timer [after [expr {$deadline - $now}] \
                [list set ::rgdb_tcl::$token 1]]
            vwait ::rgdb_tcl::$token
            after cancel $timer
            fileevent $chan readable {}
            unset -nocomplain ::rgdb_tcl::$token
        }
    } finally {
        chan configure $chan -blocking $old_blocking
    }
    return $data
}

proc cli_recv {handle args} {
    set count -1
    set timeout -1
    set hex 0

    for {set i 0} {$i < [llength $args]} {incr i} {
        set opt [lindex $args $i]
        switch -- $opt {
            -count {
                incr i
                if {$i >= [llength $args] || ![string is integer -strict [lindex $args $i]]} {
                    return -code error -errorcode [list RGDB CLI_USAGE] \
                        "cli_recv: -count requires a non-negative integer"
                }
                set count [lindex $args $i]
                if {$count < 0} {
                    return -code error -errorcode [list RGDB CLI_USAGE] \
                        "cli_recv: -count must be non-negative"
                }
            }
            -timeout {
                incr i
                if {$i >= [llength $args] || ![string is integer -strict [lindex $args $i]]} {
                    return -code error -errorcode [list RGDB CLI_USAGE] \
                        "cli_recv: -timeout requires a non-negative integer"
                }
                set timeout [lindex $args $i]
                if {$timeout < 0} {
                    return -code error -errorcode [list RGDB CLI_USAGE] \
                        "cli_recv: -timeout must be non-negative"
                }
            }
            -hex {
                set hex 1
            }
            default {
                return -code error -errorcode [list RGDB CLI_USAGE] \
                    "usage: cli_recv handle ?-count N? ?-timeout ms? ?-hex?"
            }
        }
    }

    set chan [::rgdb_tcl::_get_cli_chan $handle]
    if {$timeout >= 0} {
        set data [::rgdb_tcl::_read_with_timeout $chan $count $timeout]
    } elseif {$count >= 0} {
        set data [read $chan $count]
    } else {
        set data [read $chan]
    }

    if {$hex} {
        return [binary encode hex $data]
    }
    return $data
}

proc cli_close {handle} {
    set chan [::rgdb_tcl::_get_cli_chan $handle]
    dict unset ::rgdb_tcl::cli_channels $handle

    if {[catch {close $chan} msg opts]} {
        set ec [dict get $opts -errorcode]
        if {[lindex $ec 0] eq "CHILDSTATUS"} {
            return [lindex $ec 2]
        }
        return -options $opts $msg
    }
    return 0
}
