#pragma once
#include <sys/types.h>
using kauth_cred_t = void *;
kauth_cred_t kauth_cred_get(); int kauth_cred_ismember_gid(kauth_cred_t, gid_t, int *);
