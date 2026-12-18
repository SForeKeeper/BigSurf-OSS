#!/bin/sh
# prepare-s0ix-kit.py fixes the operation in each receipted helper.
set -efu
root=${SURFACE_DOUBLE_ROOT:-}
pmset=$root/usr/bin/pmset
sysctl=$root/usr/sbin/sysctl
ioreg=$root/usr/sbin/ioreg

fail() {
    printf 's0ix %s: %s\n' "$mode" "$1" >&2
    exit 2
}

sleep_disabled_is() {
    printf '%s\n' "$1" | /usr/bin/awk -v expected="$2" '
        $1 == "SleepDisabled" {
            found++
            if (NF != 2 || $2 != expected) bad = 1
        }
        END { exit (found == 1 && !bad) ? 0 : 1 }
    '
}

is_disabled() {
    sleep_disabled_is "$1" 1
}

is_enabled() {
    sleep_disabled_is "$1" 0
}

standing_policy() {
    # The Surface returns to this complete per-source policy after every S0ix
    # path. Darwin 25.6 pmset omits autopoweroff from its readback on this
    # machine, so the restore writes it every time and verifies every exposed
    # setting rather than treating an absent key as a nonzero value.
    printf '%s\n' "$1" | /usr/bin/awk '
        function end_source() {
            if (source && !(has_idle && has_hibernate && has_standby && has_powernap)) bad = 1
        }
        /^[^[:space:]].* Power:$/ {
            end_source(); source++
            has_idle = has_hibernate = has_standby = has_powernap = 0
        }
        $1 == "sleep"         { has_idle = 1; if ($2 != "0") bad = 1 }
        $1 == "hibernatemode" { has_hibernate = 1; if ($2 != "0") bad = 1 }
        $1 == "standby"       { has_standby = 1; if ($2 != "0") bad = 1 }
        $1 == "powernap"      { has_powernap = 1; if ($2 != "0") bad = 1 }
        $1 == "autopoweroff"  { if ($2 != "0") bad = 1 }
        END { end_source(); exit (!source || bad) ? 1 : 0 }
    '
}

restore_standing_policy() {
    "$pmset" -a disablesleep 1 sleep 0 hibernatemode 0 standby 0 autopoweroff 0 powernap 0 || {
        printf '%s\n' 'pmset could not restore the standing no-sleep policy' >&2
        return 1
    }
    global=$("$pmset" -g) || {
        printf '%s\n' 'cannot read the restored global pmset settings' >&2
        return 1
    }
    is_disabled "$global" || {
        printf '%s\n' 'SleepDisabled 1 was not read back' >&2
        return 1
    }
    custom=$("$pmset" -g custom) || {
        printf '%s\n' 'cannot read the restored per-source pmset settings' >&2
        return 1
    }
    standing_policy "$custom" || {
        printf '%s\n' 'the complete standing no-sleep policy was not read back' >&2
        return 1
    }
}

cleanup_required=0
cleanup_on_exit() {
    status=$?
    trap - EXIT HUP INT TERM
    if [ "$cleanup_required" -eq 1 ] && ! restore_standing_policy; then
        printf '%s\n' 's0ix cleanup could not restore the standing no-sleep policy' >&2
        status=2
    fi
    exit "$status"
}

begin_cleanup_guard() {
    cleanup_required=1
    trap cleanup_on_exit EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
}

end_cleanup_guard() {
    cleanup_required=0
    trap - EXIT HUP INT TERM
}

root_pm() {
    "$ioreg" -r -n IOPMrootDomain -d 1 -l -w 0
}

platform_pm() {
    "$ioreg" -r -c BigSurfS0ixPlatform -d 1 -l -w 0
}

buttons_pm() {
    "$ioreg" -r -c PlatformButtons -d 1 -l -w 0
}

xe_pm() {
    xe=$("$ioreg" -a -r -c BigSurfXe) || return 2
    state=$(printf '%s' "$xe" | /usr/bin/plutil -extract 0.BigSurfXePMJoin raw -expect string -o - - 2>/dev/null) || state=unreported
    rc=$(printf '%s' "$xe" | /usr/bin/plutil -extract 0.BigSurfXePMJoinRC raw -expect integer -o - - 2>/dev/null) || rc=unreported
    power=$(printf '%s' "$xe" | /usr/bin/plutil -extract 0.IOPowerManagement.CurrentPowerState raw -expect integer -o - - 2>/dev/null) || power=unreported
    printf 'join=%s rc=%s power=%s\n' "$state" "$rc" "$power"
}

display_pm() {
    seen=0
    for class in BigSurfIntelFramebuffer BigSurfHeadFramebuffer; do
        frames=$("$ioreg" -a -r -c "$class") || return 2
        index=0
        while printf '%s' "$frames" | /usr/bin/plutil -extract "$index.IOObjectClass" raw -expect string -o - - >/dev/null 2>&1; do
            flags=$(printf '%s' "$frames" | /usr/bin/plutil -extract "$index.IOPowerManagement.CapabilityFlags" raw -expect integer -o - -) || return 2
            printf '%s[%s] %s\n' "$class" "$index" "$flags"
            seen=$((seen + 1))
            index=$((index + 1))
        done
    done
    [ "$seen" -gt 0 ]
}

runtime_generation() {
    root_node=$("$ioreg" -n Root -d1 -a) || return 2
    printf '%s' "$root_node" |
        /usr/bin/plutil -extract BigSurfPowerS0ixRuntimeWake raw -expect integer -o - - 2>/dev/null
}

check_test_boot() {
    args=$("$sysctl" -n kern.bootargs) || fail 'running kernel boot arguments are unavailable'
    case " $args " in
        *' bigsurf-s0ix=1 '*) ;;
        *) fail 'running kernel lacks bigsurf-s0ix=1' ;;
    esac
    case " $args " in
        *' bigsurf-s4=1 '*) fail 'the S4 test argument is active' ;;
    esac
    for argument in $args; do
        case "$argument" in
            acpi=*)
                value=${argument#acpi=}
                printf '%s\n' "$value" | /usr/bin/grep -Eq '^(0[xX][0-9a-fA-F]+|[0-9]+)$' ||
                    fail 'acpi boot argument is not an integer'
                [ "$((value & 0x1010000))" -eq 0 ] || fail 'the ACPI boot argument sets bit 16 or bit 24'
                ;;
        esac
    done
    power=$(root_pm) || fail 'IOPMrootDomain is unavailable'
    printf '%s\n' "$power" | /usr/bin/grep -Eq '"IOPMDeepIdleSupported" = Yes([[:space:]]|$)' ||
        fail 'the root domain does not advertise Deep Idle'
    cpu=$("$sysctl" -n kern.bigsurf_power.s0ix_cpu) || fail 'the S0ix CPU halt readiness is unavailable'
    case " $cpu " in
        *' cpu=ready '*) ;;
        *) fail 'the S0ix CPU halt path is not ready' ;;
    esac
    case " $cpu " in
        *' cpu_phase=idle '*) ;;
        *) fail 'the S0ix CPU halt path is not idle' ;;
    esac
    platform=$(platform_pm) || fail 'the S0ix platform action readiness is unavailable'
    printf '%s\n' "$platform" | /usr/bin/grep -Eq '"BigSurfS0ixPlatform"[[:space:]]*=.*"state"[[:space:]]*=[[:space:]]*"(registered|resumed)"' ||
        fail 'the S0ix platform sleep and wake actions are not registered'
    pmc=$("$sysctl" -n kern.bigsurf_power.s0ix) || fail 'the Lunar Lake PMC readings are unavailable'
    for key in pmc=mapped pepd=queried; do
        case " $pmc " in
            *" $key "*) ;;
            *) fail "the platform readiness reading lacks $key" ;;
        esac
    done
    buttons=$(buttons_pm) || fail 'the PlatformButtons readiness is unavailable'
    printf '%s\n' "$buttons" | /usr/bin/grep -Eq '"PowerKeyWakeArmed" = Yes([[:space:]]|$)' ||
        fail 'the power-button wake route is not armed'
    join=$(xe_pm) || fail 'cannot read the BigSurfXe PM registration'
    [ "$join" = 'join=joined rc=0 power=1' ] || fail "BigSurfXe must be joined to GFX0 and powered on ($join)"
    display=$(display_pm) || fail 'the active framebuffer power flags are unavailable'
    printf '%s\n' "$display" | /usr/bin/awk '$2 % 32 >= 16 { blocked = 1 } END { exit blocked }' ||
        fail 'a BigSurf framebuffer still prevents system sleep'
}

readout() {
    label=$1
    shift
    if reading=$("$@") && [ -n "$reading" ]; then
        printf '\n[%s]\n%s\n' "$label" "$reading"
    else
        printf '\ns0ix %s: missing %s\n' "$mode" "$label" >&2
        missing=1
    fi
}

scheduled_events() {
    events=$("$pmset" -g sched) || return
    printf '%s\n' "${events:-no scheduled events}"
}

power_log() {
    "$pmset" -g log | /usr/bin/tail -80
}

xe_log() {
    ring=$(/usr/bin/mktemp -t bigsurf-s0ix-ring) || return
    if "$sysctl" -b debug.bigsurfxe_log > "$ring"; then
        /usr/bin/strings "$ring" | /usr/bin/grep -E 'what=s0ix' | /usr/bin/tail -24
    fi
    /bin/rm -f "$ring"
}

mode=${1:?expected pre, arm, sleep, run, post or disarm}
case "$mode" in
    pre|post)
        if [ "$mode" = post ]; then
            restore_standing_policy || fail 'post-wake cleanup did not restore the standing policy'
        fi
        missing=0
        readout boot_session "$sysctl" -n kern.bootsessionuuid
        readout boot_args "$sysctl" -n kern.bootargs
        readout pmset "$pmset" -g
        readout scheduled scheduled_events
        readout root_pm root_pm
        readout platform_pm platform_pm
        readout cpu_pm "$sysctl" -n kern.bigsurf_power.s0ix_cpu
        readout gpio_wake "$ioreg" -r -c BigSurfGPIO -d 1 -l -w 0
        readout button_arm buttons_pm
        readout framebuffer_pm display_pm
        readout pmc "$sysctl" kern.bigsurf_power.s0ix
        readout blockers "$sysctl" kern.bigsurf_power.s0ix_blockers
        readout power_runtime "$sysctl" kern.bigsurf_power.status kern.bigsurf_power.hwp_readback
        readout xe_pm xe_pm
        readout xe_power "$sysctl" debug.bigsurfxe_gpu_power debug.bigsurfxe_owned_ranges
        readout wifi "$ioreg" -r -c BigSurfWiFi -d 1 -l -w 0
        readout bluetooth "$ioreg" -r -c BigSurfBluetooth -d 1 -l -w 0
        if [ "$mode" = post ]; then
            readout runtime_generation runtime_generation
            readout xe_display "$ioreg" -a -r -c BigSurfXe
            readout pmset_log power_log
            readout xe_sleep_trace xe_log
            # Sched's priority wake notification can precede Watchdog rearming.
            /bin/sleep 2
        fi
        readout scheduler "$sysctl" kern.bigsurf_sched.status
        [ "$missing" -eq 0 ] || fail 'one or more readings are missing'
        ;;
    arm)
        global=$("$pmset" -g) || fail 'cannot read global pmset settings'
        is_disabled "$global" || fail 'begin from the everyday sleep-disabled policy'
        custom=$("$pmset" -g custom) || fail 'cannot read per-source pmset settings'
        standing_policy "$custom" || fail 'begin from the complete standing no-sleep policy'
        check_test_boot
        # The guard covers every failure after changing the persistent global
        # switch. A successful split arm hands cleanup to sleep.sh or disarm.sh.
        begin_cleanup_guard
        "$pmset" -a disablesleep 0 || fail 'pmset could not enable sleep'
        global=$("$pmset" -g) || fail 'cannot verify that sleep was enabled'
        is_enabled "$global" || fail 'arm readback did not show sleep enabled'
        end_cleanup_guard
        printf '%s\n' 's0ix: explicit sleep and lid sleep armed for the attended test'
        ;;
    sleep)
        # Once a split arm has enabled sleep, every return and abort restores
        # the full standing policy. This trap remains active across sleepnow
        # and therefore runs immediately after either wake or request failure.
        begin_cleanup_guard
        global=$("$pmset" -g) || fail 'cannot read global pmset settings'
        is_enabled "$global" || fail 'arm the attended test first'
        check_test_boot
        "$pmset" sleepnow
        ;;
    run)
        global=$("$pmset" -g) || fail 'cannot read global pmset settings'
        is_disabled "$global" || fail 'begin from the everyday sleep-disabled policy'
        custom=$("$pmset" -g custom) || fail 'cannot read per-source pmset settings'
        standing_policy "$custom" || fail 'begin from the complete standing no-sleep policy'
        check_test_boot
        # The combined helper removes the persistent-policy gap between a
        # successful arm process and a separately launched sleep process.
        begin_cleanup_guard
        "$pmset" -a disablesleep 0 || fail 'pmset could not enable sleep'
        global=$("$pmset" -g) || fail 'cannot verify that sleep was enabled'
        is_enabled "$global" || fail 'arm readback did not show sleep enabled'
        "$pmset" sleepnow
        ;;
    disarm)
        restore_standing_policy || fail 'could not restore the standing no-sleep policy'
        printf '%s\n' 's0ix: standing no-sleep policy restored'
        ;;
    *) fail 'unknown operation' ;;
esac
