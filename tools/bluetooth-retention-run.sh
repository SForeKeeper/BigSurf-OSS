#!/bin/sh
# #708: one remote invocation; no configuration edits or extra bridge signals.
# Host entry: python3 -I tools/surface.py root-script tools/bluetooth-retention-run.sh --timeout 120
# Stored --service --verbose setup and the lease belong to the operator; run
# outside #403's paired interval. Exit 0 requires both cases, 1 stops at the
# first failure. EVIDENCE_DIR names fresh remote raw/status/timing artifacts.
# Capture begins at the current log EOF: no historical scan or old bind marker
# is needed. Online read-only status is the kernel Reset boundary (see below).
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH
exec /usr/bin/perl - "$@" <<'PERL'
use strict;
use warnings;
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);
use POSIX qw(WNOHANG);
use Math::BigInt;
use Fcntl qw(SEEK_SET);
$|=1;

# Test injection is explicit, local and restricted to one owner-only fixture root.
# The default root-script entry has no arguments and always uses system tools.
my $testroot;
my %tool=map { $_ => ($_ eq 'launchctl' || $_ eq 'ps' ? "/bin/$_" : "/usr/sbin/$_") } qw(launchctl ps ioreg kextstat);
my $job = 'system/org.bigsurf.bluetooth';
my $bin = '/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btusb';
my $ctl = '/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btctl';
my $log = '/Library/Logs/BigSurf/bluetooth.log';
my $out = '/Users/Shared/bigsurf-708-' . time() . '-' . $$;
my %budget=(term=>5,kill=>1,bind=>15,function=>10,command=>3);
if (@ARGV) {
    @ARGV==2 && $ARGV[0] eq '--test-root' or die "usage: $0 [--test-root ABSOLUTE_FIXTURE_ROOT]\n";
    $testroot=$ARGV[1];
    $testroot =~ m{^/} && $testroot !~ m{(?:^|/)\.\.?(?:/|$)} && !-l $testroot or die "invalid test root\n";
    my @s=stat($testroot);
    @s && -d _ && $s[4]==$> && ($s[2]&0777)==0700 or die "test root must be owned by caller, mode 0700\n";
    open my $guard,'<',"$testroot/host-double-root" or die "missing test guard\n";
    <$guard> eq "BigSurf708 isolated host doubles\n" or die "invalid test guard\n";
    for my $k (keys %tool) { $tool{$k}="$testroot/bin/$k" }
    $bin="$testroot/bridge.py"; $ctl="$testroot/bin/btctl";
    for my $p (values(%tool),$ctl,$bin) { -f $p && -x $p && !-l $p or die "invalid injected executable $p\n" }
    $log="$testroot/bluetooth.log"; $out="$testroot/evidence";
    # Tighten, never expand, real elapsed-time budgets in the isolated fixture.
    %budget=(term=>0.5,kill=>0.5,bind=>4,function=>4,command=>3);
}
mkdir($out, 0700) or die "fresh output directory: $!\n";
open my $ev, '>', "$out/events.tsv" or die $!;
select((select($ev), $|=1)[0]);
print "EVIDENCE_DIR=$out\n";
my ($fh, $inode, $offset, $pending, $previous) = (undef, undef, 0, '', 0);
my ($read_offset,$pending_lo,$base_offset)=(0,undef,0);
open my $rawlog,'>',"$out/log-captured.bin" or die $!;
my @lines;
my $seq=0;
sub now { clock_gettime(CLOCK_MONOTONIC) }
sub event { my ($k,@v)=@_; print $ev join("\t",sprintf('%.9f',now()),$k,@v),"\n" }
sub fail { event('terminal_failure', @_); die "FAIL: @_\n" }
sub readfile { my ($p)=@_; open my $f,'<',$p or fail('read', $p, $!); local $/; return <$f> // '' }
sub pump {
    return unless $fh;
    my $started=now();
    my @s=stat($log); fail('log_rotated_or_truncated') unless @s && $s[1]==$inode && $s[7]>=$read_offset;
    # Freeze this read's extent. Appends during the read belong to the next
    # snapshot, never to an unbounded drain or an artificially early timestamp.
    my $end=$s[7];
    my $remaining=$end-$read_offset;
    my $cap=256*1024;
    my $seconds=0.250;
    fail('log_total_capture_limit',$end-$base_offset) if $end-$base_offset>16*1024*1024;
    fail('log_snapshot_size_limit',$remaining,$cap) if $remaining>$cap;
    my $lower=defined($pending_lo) ? $pending_lo : $previous;
    while ($remaining>0) {
        my $want=$remaining<65536 ? $remaining : 65536;
        my $n=sysread($fh,my $b,$want); defined($n) && $n>0 or fail('log_snapshot_short_read',$!);
        $read_offset+=$n; $remaining-=$n; $pending.=$b;
        print $rawlog $b or fail('raw_log_write',$!);
        fail('log_snapshot_time_limit',$seconds) if now()-$started>$seconds;
    }
    my $upper=now(); # AFTER every byte in this fixed-size snapshot was read.
    # One linear scan and one remainder copy, not a destructive substitution
    # of the entire remaining buffer for every line (quadratic on old logs).
    my $cursor=0;
    while (1) {
        my $newline=index($pending,"\n",$cursor); last if $newline<0;
        my $line=substr($pending,$cursor,$newline-$cursor+1);
        my $start=$offset; $offset+=length($line); $cursor=$newline+1;
        push @lines,{text=>$line,offset=>$start,lo=>$lower,hi=>$upper};
        print $ev join("\t",sprintf('%.9f',$upper),'log',$start,sprintf('%.9f',$lower),$line);
        fail('log_snapshot_time_limit',$seconds) if now()-$started>$seconds;
    }
    substr($pending,0,$cursor,'') if $cursor;
    $pending_lo=length($pending) ? $lower : undef;
    # The previous snapshot's START is a conservative lower bound even for
    # appends excluded by its fixed filesize, and for split/incomplete lines.
    $previous=$started;
}
sub spawn {
    my ($name,@argv)=@_; my $base="$out/".(++$seq)."-$name";
    my $pid=fork(); defined($pid) or fail('fork',$!);
    if (!$pid) {
        $ENV{BIGSURF_708_COMMAND_LABEL}=$name if $testroot;
        open STDOUT,'>',"$base.stdout" or POSIX::_exit(120);
        open STDERR,'>',"$base.stderr" or POSIX::_exit(120);
        open my $t,'>',"$base.start" or POSIX::_exit(120);
        printf $t "%.9f\n",now(); close $t;
        exec {$argv[0]} @argv or POSIX::_exit(127);
    }
    event('command_start',$name,$pid,$base,join(' ',@argv));
    return {pid=>$pid,base=>$base,start=>now(),name=>$name};
}
sub finish {
    my ($c,$timeout,$allow)=@_;
    $timeout=$budget{command} if $timeout>$budget{command};
    while (1) {
        pump(); my $r=waitpid($c->{pid},WNOHANG);
        if ($r==$c->{pid}) { $c->{status}=$?; last }
        fail('command_wait_error',$c->{name}) if $r<0;
        # Do not signal a hung command or a bridge wrapper. Terminal failure leaves
        # the command PID recorded; no second trial or automatic cleanup signal.
        fail('command_timeout',$c->{name},$c->{pid}) if now()-$c->{start}>$timeout;
        select undef,undef,undef,0.005;
    }
    event('command_end',$c->{name},$c->{status});
    fail('command_failed',$c->{name},$c->{status}) if $c->{status} && !$allow;
    return readfile("$c->{base}.stdout");
}
sub command { my ($name,$timeout,@argv)=@_; return finish(spawn($name,@argv),$timeout,0) }
sub jobpid { my ($s)=@_; return $s =~ /^\s*pid = (\d+)\s*$/m ? 0+$1 : 0 }
sub verified {
    my ($tag)=@_; my $j=command("$tag-job",2,$tool{launchctl},'print',$job);
    my $p=jobpid($j); fail('no_job_pid',$tag) unless $p>1;
    my $comm=command("$tag-path",2,$tool{ps},'-p',"$p",'-o','comm='); $comm =~ s/\s+$//;
    fail('unexpected_executable',$p,$comm) unless $comm eq $bin;
    my $args=command("$tag-args",2,$tool{ps},'-p',"$p",'-o','args=');
    fail('service_not_configured') unless $args =~ /(?:^|\s)--service(?:\s|$)/;
    # --verbose only adds per-command HCI; the acceptance lines (controller start state, own Reset) are
    # logged either way, so its absence is recorded, not refused.
    event('service_verbose', $args =~ /(?:^|\s)--verbose(?:\s|$)/ ? 'present' : 'absent');
    if ($testroot) {
        my $actual=command("$tag-real-process",1,'/bin/ps','-p',"$p",'-o','args=');
        fail('test_target_not_fixture_process',$p) unless $actual =~ /(?:^|\s)\Q$bin\E(?:\s|$)/;
    }
    event('verified_pid',$tag,$p,$comm); return $p;
}
sub snapshot_start {
    my ($name)=@_; event('snapshot_requested',$name);
    return [$name,spawn("$name-ioreg",$tool{ioreg},'-a','-r','-c','BigSurfBluetooth'),
      spawn("$name-status",$ctl,'status'),
      spawn("$name-loaded",$tool{kextstat},'-b','org.bigsurf.BigSurfBluetooth')];
}
sub prop {
    my ($xml,$key)=@_;
    my @v=($xml =~ m{<key>\Q$key\E</key>\s*(?:<(?:integer|string)[^>]*>([^<]*)</(?:integer|string)>|<(true|false)\s*/>)}g);
    my @defined=grep {defined} @v;
    fail('missing_or_ambiguous_registry_key',$key) unless @defined==1;
    return $defined[0];
}
# IORegistryEntryID exists on every node of the `ioreg -a -r -c BigSurfBluetooth` subtree, so scanning the dump
# for it is always ambiguous. The service's is the one in the node that also carries FirmwareRunning: read it from
# the last IORegistryEntryID before that key, never from the whole dump.
sub service_id {
    my ($xml)=@_;
    my $at=index($xml,'<key>FirmwareRunning</key>');
    fail('missing_service_node') if $at<0;
    my $head=substr($xml,0,$at);
    my $id_at=rindex($head,'<key>IORegistryEntryID</key>');
    fail('missing_service_node') if $id_at<0;
    my ($v)=substr($xml,$id_at) =~ m{<key>IORegistryEntryID</key>\s*<(?:integer|string)[^>]*>([^<]*)</(?:integer|string)>};
    fail('missing_service_node') unless defined $v;
    return $v;
}
sub snapshot_finish {
    my ($s)=@_; my ($name,$ir,$st,$kl)=@$s;
    my $xml=finish($ir,3,0); my $status=finish($st,3,0); my $loaded=finish($kl,3,0);
    my %r; $r{IORegistryEntryID}=service_id($xml); for my $k (qw(FirmwareStartAttempts FirmwareRunning OperationalBootComplete FirmwarePowerState RuntimeState RuntimeLastError TransportFault Generation)) { $r{$k}=prop($xml,$k) }
    my @uuids=($loaded =~ /([A-Fa-f0-9]{8}(?:-[A-Fa-f0-9]{4}){3}-[A-Fa-f0-9]{12})/g);
    fail('loaded_runtime_uuid_unavailable',$name) unless @uuids==1; $r{uuid}=uc($uuids[0]);
    for my $k (qw(state generation writableSlots commandCredits nativeAdapterBound lastError)) {
        $status =~ /\bclient\.\Q$k\E=(\S+)/ or fail('missing_status_field',$name,$k); $r{"client.$k"}=$1;
    }
    event('snapshot_complete',$name,map {"$_=$r{$_}"} sort keys %r); return \%r;
}
sub healthy {
    my ($r,$base,$slots)=@_;
    for my $kv ([FirmwareRunning=>'true'],[OperationalBootComplete=>'true'],[FirmwarePowerState=>'D0'],[RuntimeState=>'2'],[RuntimeLastError=>'0'],[TransportFault=>'false'],['client.state'=>'Online'],['client.nativeAdapterBound'=>'0']) {
        fail('unhealthy',@$kv,$r->{$kv->[0]}) unless $r->{$kv->[0]} eq $kv->[1];
    }
    fail('client_last_error',$r->{'client.lastError'}) unless $r->{'client.lastError'} =~ /^(?:0|0x0+)$/;
    fail('writable_slots',$r->{'client.writableSlots'}) if $slots && $r->{'client.writableSlots'} ne '1';
    if ($base) { for my $k (qw(IORegistryEntryID uuid FirmwareStartAttempts)) { fail('retention_changed',$k,$base->{$k},$r->{$k}) unless $base->{$k} eq $r->{$k} } }
}
sub reset_counts {
    my ($a)=@_; my ($submit,$complete,$rx,$host)=(0,0,0,0); my $hci=0;
    for (@$a) {
        $submit++ if $_->{text}=~/own Reset submitted /;
        $complete++ if $_->{text}=~/own Reset complete generation=/;
        $rx++ if $_->{text}=~/HCI receive CommandComplete .*opcode=0x0c03 status=0x00\b/;
        $host++ if $_->{text}=~/HCI host-command command opcode=0x0c03\b/;
        $hci=1 if $_->{text}=~/HCI (?:host-command command|receive CommandComplete) .*opcode=0x0c03\b/;
    }
    return ($submit,$complete,$rx,$host,$hci);
}
my $success=eval {
    fail('must_be_root') unless $>==0 || $testroot;
    event('clock','CLOCK_MONOTONIC',now());
    open $fh,'<',$log or fail('open_log',$!);
    my @initial=stat($fh); @initial or fail('stat_log',$!);
    $inode=$initial[1]; $base_offset=$initial[7];
    $offset=$read_offset=$base_offset;
    defined(sysseek($fh,$base_offset,SEEK_SET)) or fail('seek_log_epoch',$!);
    event('log_capture_base',$base_offset,'capture=new-bytes-only','raw=log-captured.bin');
    $previous=now();
    my $pid=verified('initial');
    my $baseline=snapshot_finish(snapshot_start('baseline')); healthy($baseline,undef,1);
    my $attempt=Math::BigInt->new($baseline->{FirmwareStartAttempts});
    fail('firmware_start_attempts_out_of_range') unless $attempt>=1 && $attempt<Math::BigInt->new('18446744073709551615');
    my $before=$baseline;
    for my $case (['term','TERM',$budget{term}],['kill','KILL',$budget{kill}]) {
        my ($name,$signal,$limit)=@$case;
        $before=snapshot_finish(snapshot_start("$name-before")); healthy($before,$baseline,1);
        my $target=verified("$name-target"); fail('unexpected_replacement_before_signal',$pid,$target) unless $pid==$target;
        pump();
        # prepareHCIReset publishes Recovering under stateLock before returning;
        # read-only Online status plus a free TX slot is our current boundary,
        # not a historical daemon log marker. A concurrent Reset that crosses
        # this snapshot remains subject to strict case generation reconciliation.
        fail('boundary_generation_mismatch') unless $before->{Generation} eq $before->{'client.generation'};
        my $index=@lines; my $startoffset=$offset;
        # No external command, snapshot, or log parse between observed death and
        # fork of kickstart. last_alive provides a conservative true-death bound.
        my $sent=now(); my $kr=kill $signal,$pid; event('signal_requested',$name,$signal,$pid,$sent,$kr,0+$!);
        fail('signal_failed',$name) unless $kr==1;
        my $last_alive=$sent;
        while (kill(0,$pid)) {
            fail('death_deadline',$name) if now()-$sent>$limit;
            # The already-open log retains these bytes; consume them only after
            # kickstart, so log processing cannot consume the 250 ms budget.
            $last_alive=now(); select undef,undef,undef,0.005;
        }
        my $death=now();
        # Launch death/status capture and gap snapshot without awaiting them.
        my $exitjob=spawn("$name-exit-job",$tool{launchctl},'print',$job);
        my $kick=spawn("$name-kickstart",$tool{launchctl},'kickstart',$job);
        my $gap=snapshot_start("$name-gap-available");
        event('death_observed',$name,$pid,$sent,$last_alive,$death,($death-$sent)*1000,$startoffset);
        fail('death_deadline',$name) if $death-$sent>$limit;
        my $kicktext=finish($kick,2,1); my $kicktime=0+readfile("$kick->{base}.start");
        event('restart_request',$name,$kicktime,($kicktime-$death)*1000,($kicktime-$last_alive)*1000,$kick->{status});
        fail('restart_request_deadline',$name) if $kicktime-$last_alive>0.250;
        # launchctl can say already running if KeepAlive won. Never add -k.
        if ($kick->{status}) {
            my $e=readfile("$kick->{base}.stderr").$kicktext;
            fail('kickstart_failed',$name,$e) unless $e=~/already running|service is running/i;
        }
        my $exitinfo=finish($exitjob,2,0);
        if ($signal eq 'TERM') { fail('normal_exit_not_established',$name) unless $exitinfo=~/last exit code = 0\b/ && $exitinfo!~/last terminating signal =/ }
        else { fail('signal_death_not_established',$name) unless $exitinfo=~/last terminating signal = (?:9\b|.*(?:Killed|SIGKILL))/i }
        my $gapdata=snapshot_finish($gap);
        for my $k (qw(IORegistryEntryID uuid FirmwareStartAttempts)) { fail('gap_retention_changed',$k) unless $gapdata->{$k} eq $baseline->{$k} }
        my ($bind,$ready,$reply,$forward,$tx,$txdone,$newpid,$newpid_time);
        my %received;
        my $scan=$index;
        while (1) {
            pump();
            while ($scan<@lines) {
                my $l=$lines[$scan++]; my $t=$l->{text};
                fail('firmware_or_recovery_episode',$name,$t) if $t=~/service recovery:|iml-secure-download|operational-secure-download|own Reset sequence (?:timeout|mismatch)/;
                $bind=$l if !$bind && $t=~/\bbound generation=(\d+)/;
                $ready=$l if $bind && $t=~/controller ready uuid=/;
                $tx=$l if $bind && $t=~/HCI submit command opcode=/;
                $txdone=$l if $tx && $t=~/record kind=2 .*status=0x00000000\b/;
                if ($bind && $t=~/HCI receive CommandComplete .*opcode=0x(1001|1009) status=0x00\b/) { $received{$1}=$l }
                if ($bind && $t=~/HCI service CommandComplete .*opcode=0x(1001|1009) status=0x00\b/ && $received{$1}) {
                    $reply=$received{$1}; $forward=$l;
                }
            }
            if (!$newpid) {
                my $j=command("$name-replacement-job",1,$tool{launchctl},'print',$job); my $p=jobpid($j);
                if ($p && $p!=$pid) { $newpid=$p; $newpid_time=now(); event('replacement_pid_observed',$name,$p,$newpid_time); fail('new_pid_deadline',$name) if $newpid_time-$last_alive>$budget{bind} }
            }
            fail('bind_deadline',$name) if (!$bind || !$newpid) && now()-$last_alive>$budget{bind};
            fail('bind_observed_late',$name) if $bind && $bind->{hi}-$last_alive>$budget{bind};
            if ($bind) {
                fail('functional_deadline',$name) if (!$ready || !$reply || !$forward || !$tx || !$txdone) && now()-$bind->{lo}>$budget{function};
                last if $ready && $reply && $forward && $tx && $txdone && $newpid;
            }
            select undef,undef,undef,0.005;
        }
        for ($ready,$reply,$forward) { fail('functional_observed_late',$name) if $_->{hi}-$bind->{lo}>$budget{function} }
        my $p=verified("$name-replacement"); fail('replacement_pid_mismatch') unless $p==$newpid;
        my $after=snapshot_finish(snapshot_start("$name-after")); healthy($after,$baseline,1);
        pump(); my @case_lines=@lines[$index..$#lines];
        for my $l (@case_lines) {
            fail('firmware_or_recovery_episode',$name,$l->{text}) if $l->{text}=~/service recovery:|iml-secure-download|operational-secure-download|own Reset sequence (?:timeout|mismatch)/;
        }
        fail('graceful_stop_marker_missing') if $signal eq 'TERM' && !grep($_->{text}=~/stop: signal/,@case_lines);
        fail('unexpected_graceful_stop_in_crash') if $signal eq 'KILL' && grep($_->{text}=~/stop: signal/,@case_lines);
        my ($sub,$done,$receive,$host,$hci)=reset_counts(\@case_lines);
        my $delta=Math::BigInt->new($after->{Generation})->bsub($before->{Generation});
        event('generation_accounting',$name,$before->{Generation},$after->{Generation},"$delta",$sub,$done,
            $hci ? $receive : 'absent (not verbose)',$hci ? $host : 'absent (not verbose)',
            'bind_line='.$bind->{text},'status_generation='.$after->{'client.generation'});
        # The reset count is the unguarded `own Reset submitted/complete` pair; the HCI 0x0c03 counters exist only
        # under --verbose, so they corroborate the count when present and are never read as "zero resets".
        fail('reset_generation_unreconciled',$name)
            unless $sub==$done && $delta==$done && (!$hci || ($done==$receive && $host==$done));
        my ($bg)=$bind->{text}=~/bound generation=(\d+)/;
        fail('bind_generation_mismatch',$name) unless $bg eq $before->{Generation};
        fail('status_generation_mismatch',$name) unless $after->{'client.generation'} eq $after->{Generation};
        my $expected=Math::BigInt->new($before->{Generation});
        for my $l (@case_lines) {
            if ($l->{text}=~/own Reset complete generation=(\d+)/) {
                $expected->binc(); fail('reset_marker_generation_mismatch',$name,$1,"$expected") unless "$expected" eq $1;
            }
        }
        # Only the documented Reset Recovering state (5) may relax Online.
        # All firmware/error/identity fields still have to remain healthy.
        if ($gapdata->{RuntimeState} eq '5' && $done>0 && $gapdata->{'client.state'} eq 'Recovering') {
            my %online=%$gapdata; $online{RuntimeState}='2'; $online{'client.state'}='Online'; healthy(\%online,$baseline,0);
            event('gap_reset_recovering_accounted',$name,$gapdata->{Generation});
        } else { healthy($gapdata,$baseline,0) }
        event('case_pass',$name,'old_pid='.$pid,'new_pid='.$newpid,'log_start='.$startoffset,'log_end='.$offset,
          'bind_monotonic='.$bind->{hi},'ready_monotonic='.$ready->{hi},'receive_monotonic='.$reply->{hi},
          'forward_monotonic='.$forward->{hi},'commandCredits='.$after->{'client.commandCredits'});
        $pid=$newpid;
    }
    event('terminal_pass','exactly_two_cases'); print "PASS evidence=$out\n"; 1;
};
if (!$success) {
    my $error=$@ || 'unknown failure'; event('terminal_failure_exception',$error);
    # Evidence only: no restart, retry, signal, configuration edit or acceptance
    # reevaluation. Disarm the failed log reader while collecting final state.
    $fh=undef;
    eval { snapshot_finish(snapshot_start('terminal')); command('terminal-job',2,$tool{launchctl},'print',$job); 1 }
      or event('terminal_collection_incomplete',$@);
    print STDERR "$error evidence=$out\n"; exit 1;
}
exit 0;
PERL
