// SPDX-License-Identifier: GPL-2.0-or-later
// Shared-CNVi ownership used by the Bluetooth transport while Wi-Fi owns a
// product reset. Hardware stop/start calls are replaced; protocol state is real.
#include "../../CNViTopReset.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using namespace bigsurf::cnvi;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}

static void ownershipAndStaleCompletion() {
    SharedResetGate gate;
    check(gate.allowsLocalRecovery(),"Bluetooth local recovery starts admitted");
    check(!gate.begin(0,1,true) && !gate.begin(1,0,true) && !gate.begin(1,2,true,0),"zero ownership fields are refused");
    check(gate.begin(7,9,true,11) && gate.active() && gate.restartRequired(),"Wi-Fi owns the shared reset and online Bluetooth must restart");
    check(!gate.allowsLocalRecovery() && !gate.begin(8,10,true,11),"concurrent Bluetooth FLR/PLDR or another TOP owner is excluded");
    check(!gate.finish(6,9,11) && !gate.finish(7,8,11) && !gate.finish(7,9,12) && gate.active(),
          "stale generation, token or provider cannot release ownership");
    check(gate.finish(7,9,11) && gate.allowsLocalRecovery(),"matching exact provider completion releases local recovery");
    check(!gate.finish(7,9,11),"a duplicate completion is stale");
}
static void offlineFollower() {
    SharedResetGate gate;
    check(gate.begin(1,2,false) && !gate.restartRequired(),"an offline Bluetooth function quiesces without inventing a restart");
    check(!bluetoothRestartRequired(true,true,gate.restartRequired(),true,true),
          "completion leaves an offline Bluetooth follower stopped");
    check(bluetoothRestartRequired(true,true,true,true,true),
          "completion restarts an online Bluetooth follower");
    check(!bluetoothRestartRequired(true,true,true,false,true) &&
          !bluetoothRestartRequired(true,true,true,true,false),
          "a power transition cancels the follower restart");
    check(gate.finish(1,2),"offline follower completes the same generation");
}

struct JointRun {
    WifiResetTransaction wifi;
    SharedResetGate bluetooth;
    std::vector<std::string> order;
    bool prepare=true,reset=true,wifiRestart=true,bluetoothRestart=true;
    bool run() {
        if(wifi.observe(0,TopFatalBit)!=WifiResetTransaction::FatalObservation::Requested)return false;
        order.push_back("wifi-fatal");
        if(!prepare || !bluetooth.begin(wifi.generation(),wifi.token(),true))return false;
        wifi.markPrepared(true);order.push_back("bluetooth-quiesced");
        order.push_back("wifi-quiesced");
        wifi.record(!reset?HandshakeResult::Timeout:wifiRestart?HandshakeResult::Complete:HandshakeResult::RestartFailed);
        order.push_back(reset?"product-reset-complete":"product-reset-failed");
        if(reset && wifiRestart)order.push_back("wifi-restarted");
        const bool matched=bluetooth.finish(wifi.generation(),wifi.token());
        if(matched && reset && bluetoothRestart)order.push_back("bluetooth-restarted");
        const bool wifiUsable=wifi.finish(reset && wifiRestart);
        return wifiUsable && matched && bluetoothRestart;
    }
};
static void orderingAndFailures() {
    JointRun success;
    check(success.run(),"one product reset restores both transports");
    const std::vector<std::string> expected={"wifi-fatal","bluetooth-quiesced","wifi-quiesced","product-reset-complete","wifi-restarted","bluetooth-restarted"};
    check(success.order==expected,"Bluetooth quiesces before the product reset and restarts after Wi-Fi");
    JointRun resetFailure;resetFailure.reset=false;
    check(!resetFailure.run() && resetFailure.order.back()=="product-reset-failed" && resetFailure.bluetooth.allowsLocalRecovery(),
          "TOP-reset timeout propagates and releases the matching Bluetooth generation without restart");
    JointRun wifiFailure;wifiFailure.wifiRestart=false;
    check(!wifiFailure.run() && wifiFailure.order.back()=="bluetooth-restarted","Bluetooth still restarts after TOP_READY when Wi-Fi restart fails");
    JointRun bluetoothFailure;bluetoothFailure.bluetoothRestart=false;
    check(!bluetoothFailure.run() && bluetoothFailure.order.back()=="wifi-restarted","Bluetooth restart failure is not hidden by Wi-Fi success");
    JointRun prepareFailure;prepareFailure.prepare=false;
    check(!prepareFailure.run() && prepareFailure.order.size()==1 && prepareFailure.wifi.required(),
          "Bluetooth handoff refusal performs no product reset and remains inside the caller's recovery attempt");
}
int main(){ownershipAndStaleCompletion();offlineFollower();orderingAndFailures();
    std::printf("PASS SharedResetTests checks=%u\n",checks);}
