#pragma once
using proc_t = void *; proc_t proc_self(); int proc_is64bit(proc_t); void proc_rele(proc_t);
