/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ServiceRuntime.h"
/* Test-only entry point: same policy, files, lock and exec as production.
 * Replaces root-launchd/IOKit discovery with an isolated root path and en7. */
int main(int argc,char **argv) {
    if(argc!=2)return 2;
    struct BSServiceRuntime runtime;if(BSServicePrepare(argv[1],&runtime))return 78;
    BSServiceExec(&runtime,"en7");BSServiceClose(&runtime);return 71;
}
