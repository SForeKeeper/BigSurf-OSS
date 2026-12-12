/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ServiceConfig.h"
#include "../SecretStore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
static void check(int yes,const char *why){++checks;if(!yes){fprintf(stderr,"FAIL %s\n",why);exit(1);}}
int main(void) {
    struct BSServiceProfiles profiles;char output[BS_SERVICE_CONFIG_MAX];
    const char *good="# Metadata only\nnetwork first wpa2 6c6162 0 20\nnetwork second sae-h2e 0001FF 0 -10\nnetwork third transition 4142 0 999\nnetwork fourth open 00 0 -999\n";
    check(!BSServiceParse(good,strlen(good),&profiles) && profiles.count==4,"all implemented network modes parsed");
    check(!strcmp(profiles.entries[1].ssid,"0001ff") && profiles.entries[1].hidden==0 && profiles.entries[1].priority==-10,"SSID normalized as bytes and priority retained");
    check(!BSServiceRender(&profiles,"/private/service",output,sizeof(output)),"metadata rendered");
    check(strstr(output,"key_mgmt=SAE FT-SAE\n proto=RSN\n pairwise=CCMP\n group=CCMP\n ieee80211w=2\n psk=ext:second\n")!=NULL,"SAE forces PMF and external credential");
    check(strstr(output,"key_mgmt=WPA-PSK WPA-PSK-SHA256 SAE") && strstr(output,"update_config=0") && strstr(output,"sae_pwe=2") && !strstr(output,"password="),"default permits SAE H2E and legacy interoperablity");
    check(strstr(output,"psk=ext:second\n sae_pwe=1\n")!=NULL,"H2E-only policy is explicit per network");
    check(BSServiceRender(&profiles,"/private/service",output,10)<0,"truncation rejected");
    const char *bad[]={"", "network x wpa2 123 0 0", "network x wpa2 zz 0 0", "network x eap 12 0 0", "network x sae 12 2 0", "network x sae 12 0 +2", "network x sae 12 0 1000", "network x sae 12 0 -", "network ../x sae 12 0 0", "network x sae 12 0 0 extra", "network x sae 12 0", "psk=secret", "ctrl_interface=/tmp/control", "network x open 12 0 0\nnetwork x open 13 0 0", "network x open 12 0 0\nnetwork y open 12 0 0", "network x open 12 0 0\nnetwork y open 12 0 0\0suffix",NULL};
    for(unsigned i=0;bad[i];++i)check(BSServiceParse(bad[i],strlen(bad[i]),&profiles)<0,"invalid metadata rejected");
    const char embedded[]="network x open 12 0 0\0bad";
    check(BSServiceParse(embedded,sizeof(embedded)-1,&profiles)<0,"embedded NUL rejected");
    const char *hidden="network hidden sae 6c6162 1 0\n";
    check(!BSServiceParse(hidden,strlen(hidden),&profiles) && profiles.entries[0].hidden==1,
          "hidden profile retains directed discovery requirement");
    char large[9000];memset(large,'x',sizeof(large));check(BSServiceParse(large,sizeof(large),&profiles)<0,"oversize rejected");
    size_t used=0;for(unsigned i=0;i<32;++i)used+=(size_t)snprintf(large+used,sizeof(large)-used,"network n%u open %02x 0 0\n",i,i);
    check(!BSServiceParse(large,used,&profiles) && profiles.count==32,"maximum network count accepted");
    used+=(size_t)snprintf(large+used,sizeof(large)-used,"network n32 open 20 0 0\n");
    check(BSServiceParse(large,used,&profiles)<0,"too many networks rejected");
    check(BSServiceRootValid("/Library/Application Support/BigSurf/WiFi"),"production root accepted");
    check(!BSServiceRootValid("relative") && !BSServiceRootValid("/bad\nctrl_interface=x") && !BSServiceRootValid("/bad#comment") && !BSServiceRootValid("/bad\\path"),"root cannot inject configuration");
    memset(large,'x',100);large[0]='/';large[100]=0;check(!BSServiceRootValid(large),"socket length budget enforced");
    const unsigned char passphrase[]="password";
    check(!BSServiceValidateCredential(0,NULL,0) && BSServiceValidateCredential(0,passphrase,sizeof(passphrase)-1)<0,
          "open networks accept only empty credentials");
    for(unsigned mode=1;mode<=5;++mode)
        check(!BSServiceValidateCredential(mode,passphrase,sizeof(passphrase)-1),"shared password accepted for protected mode");
    for(unsigned mode=0;mode<=5;++mode)
        check(BSServiceValidateCredential(mode,NULL,0)==(mode==0?0:-1),"empty credential accepted only for open mode");
    check(!BSServiceValidateCredential(2,(const unsigned char *)"x",1) &&
          !BSServiceValidateCredential(4,(const unsigned char *)"x",1),
          "SAE-only modes accept one non-NUL credential byte");
    const unsigned char seven[]="1234567",eight[]="12345678";
    unsigned char sixtyThree[63];memset(sixtyThree,'a',sizeof(sixtyThree));
    unsigned char mixedHex[64];memset(mixedHex,'a',sizeof(mixedHex));mixedHex[31]='A';
    check(BSServiceValidateCredential(1,seven,7)<0 && BSServiceValidateCredential(3,seven,7)<0 &&
          BSServiceValidateCredential(5,seven,7)<0,"WPA2 and transition modes reject 7-byte passphrases");
    check(!BSServiceValidateCredential(1,eight,8) && !BSServiceValidateCredential(3,eight,8) &&
          !BSServiceValidateCredential(5,eight,8),"WPA2 and transition modes accept 8-byte passphrases");
    check(!BSServiceValidateCredential(1,sixtyThree,sizeof(sixtyThree)) &&
          !BSServiceValidateCredential(3,sixtyThree,sizeof(sixtyThree)) &&
          !BSServiceValidateCredential(5,sixtyThree,sizeof(sixtyThree)),"WPA2 and transition modes accept 63-byte passphrases");
    check(!BSServiceValidateCredential(1,mixedHex,sizeof(mixedHex)) &&
          BSServiceValidateCredential(3,mixedHex,sizeof(mixedHex))<0 &&
          BSServiceValidateCredential(5,mixedHex,sizeof(mixedHex))<0,
          "64-byte mixed-case hexadecimal raw PSK is WPA2-only");
    unsigned char maximumSecret[BS_SECRET_MAX+1];memset(maximumSecret,'x',sizeof(maximumSecret));
    check(!BSServiceValidateCredential(2,maximumSecret,1) && !BSServiceValidateCredential(4,maximumSecret,1) &&
          !BSServiceValidateCredential(2,maximumSecret,BS_SECRET_MAX) &&
          !BSServiceValidateCredential(4,maximumSecret,BS_SECRET_MAX) &&
          BSServiceValidateCredential(2,maximumSecret,sizeof(maximumSecret))<0 &&
          BSServiceValidateCredential(4,maximumSecret,sizeof(maximumSecret))<0,
          "SAE-only modes accept 1 through store-limit non-NUL bytes only");
    check(BSServiceValidateCredential(1,(const unsigned char *)"bad-key",7)<0 &&
          BSServiceValidateCredential(1,(const unsigned char *)"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaag",64)<0 &&
          BSServiceValidateCredential(6,passphrase,sizeof(passphrase)-1)<0,
          "malformed raw key and unknown mode rejected");
    const unsigned char embeddedNul[]={'p','a','s','s',0,'w','o','r','d'};
    check(BSServiceValidateCredential(2,embeddedNul,sizeof(embeddedNul))<0 &&
          BSServiceValidateCredential(2,NULL,8)<0,"embedded NUL and missing bytes rejected");
    check(BSServiceInterfaceValid("en7") && BSServiceInterfaceValid("en123"),"Ethernet interface accepted");
    const char *names[]={"en","lo0","en-1","en1/other","en1\n","-Dnone","en12345678901234x",NULL};
    for(unsigned i=0;names[i];++i)check(!BSServiceInterfaceValid(names[i]),"untrusted interface rejected");
    printf("PASS ServiceConfigTests checks=%u\n",checks);return 0;
}
