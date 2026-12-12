/* SPDX-License-Identifier: MIT */
#include "bva_capture_mach.h"
#include "bva_capture_transport.h"
#include <bsm/libbsm.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_param.h>
#include <pthread.h>
#include <stdlib.h>
#include <spawn.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
enum { CHECKIN = 0x425601, ACCEPT, SURFACE };
static pthread_mutex_t spawn_registration_lock = PTHREAD_MUTEX_INITIALIZER;
static void drop_registered(mach_port_array_t ports, mach_msg_type_number_t count)
{
    for (unsigned i = 0; i < count; ++i)
        if (MACH_PORT_VALID(ports[i])) mach_port_deallocate(mach_task_self(), ports[i]);
    if (ports) vm_deallocate(mach_task_self(), (vm_address_t)ports, count * sizeof(*ports));
}
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t right;
    uint32_t version, sequence;
} packet;
static int receive_port(mach_port_t *port)
{
    kern_return_t k = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, port);
    if (k) { errno = EIO; return -1; }
    k = mach_port_insert_right(mach_task_self(), *port, *port, MACH_MSG_TYPE_MAKE_SEND);
    if (k) {
        mach_port_mod_refs(mach_task_self(), *port, MACH_PORT_RIGHT_RECEIVE, -1);
        *port = MACH_PORT_NULL; errno = EIO; return -1;
    }
    return 0;
}
static mach_msg_timeout_t remaining(double deadline)
{
    double left = deadline - bva_capture_now();
    if (left <= 0) return 0;
    return left >= UINT_MAX / 1000.0 ? UINT_MAX : (unsigned)(left * 1000) + 1;
}
static int send_right(mach_port_t destination, mach_port_t right, unsigned kind, unsigned sequence, double deadline)
{
    packet p = {0};
    p.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    p.header.msgh_size = sizeof(p); p.header.msgh_remote_port = destination; p.header.msgh_id = kind;
    p.body.msgh_descriptor_count = 1;
    p.right.name = right; p.right.disposition = MACH_MSG_TYPE_COPY_SEND; p.right.type = MACH_MSG_PORT_DESCRIPTOR;
    p.version = 1; p.sequence = sequence;
    kern_return_t k = mach_msg(&p.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(p), 0, MACH_PORT_NULL,
                               remaining(deadline), MACH_PORT_NULL);
    if (k) { errno = k == MACH_SEND_TIMED_OUT ? ETIMEDOUT : EIO; return -1; }
    return 0;
}
static mach_port_t receive_right(mach_port_t port, pid_t expected, unsigned kind, unsigned sequence, double deadline)
{
    struct { packet message; mach_msg_max_trailer_t trailer; } buffer = {0};
    packet *p = &buffer.message;
    kern_return_t k = mach_msg(&p->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
        0, sizeof(buffer), port, remaining(deadline), MACH_PORT_NULL);
    if (k) {
        fprintf(stderr, "capture Mach receive: %s (0x%x)\n", mach_error_string(k), k);
        errno = k == MACH_RCV_TIMED_OUT ? ETIMEDOUT : EIO; return MACH_PORT_NULL;
    }
    mach_msg_audit_trailer_t *audit = (void *)((char *)p + round_msg(p->header.msgh_size));
    int valid = p->header.msgh_size == sizeof(packet) && p->header.msgh_id == (int)kind &&
        (p->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) && p->body.msgh_descriptor_count == 1 &&
        p->right.type == MACH_MSG_PORT_DESCRIPTOR && p->right.disposition == MACH_MSG_TYPE_PORT_SEND &&
        MACH_PORT_VALID(p->right.name) && p->version == 1 && p->sequence == sequence &&
        audit->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 && audit->msgh_trailer_size >= sizeof(*audit) &&
        audit_token_to_pid(audit->msgh_audit) == expected && audit_token_to_euid(audit->msgh_audit) == geteuid();
    if (!valid) {
        fprintf(stderr, "capture Mach invalid message: size=%u expected=%zu kind=%d expected=%u descriptors=%u disposition=%u version=%u sequence=%u expected=%u\n",
            p->header.msgh_size, sizeof(packet), p->header.msgh_id, kind, p->body.msgh_descriptor_count,
            p->right.disposition, p->version, p->sequence, sequence);
        mach_msg_destroy(&p->header); errno = EPROTO; return MACH_PORT_NULL;
    }
    return p->right.name; /* Received SEND right is now caller-owned. */
}
int bva_capture_parent_channel(bva_capture_channel *c)
{
    memset(c, 0, sizeof(*c)); return receive_port(&c->checkin);
}
pid_t bva_capture_spawn(bva_capture_channel *c, const char *path, char *const *argv, char *const *env,
                        int input, int output, int error)
{
    posix_spawnattr_t attr; posix_spawn_file_actions_t actions;
    int e = posix_spawnattr_init(&attr); if (e) { errno = e; return -1; }
    e = posix_spawn_file_actions_init(&actions);
    if (e) { posix_spawnattr_destroy(&attr); errno = e; return -1; }
    e = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    if (!e) e = posix_spawn_file_actions_adddup2(&actions, input, 0);
    if (!e) e = posix_spawn_file_actions_adddup2(&actions, output, 1);
    if (!e) e = posix_spawn_file_actions_adddup2(&actions, error, 2);
    char directory[PATH_MAX];
    if (!e && (path[0] != '/' || strlen(path) >= sizeof(directory))) e = EINVAL;
    if (!e) {
        strcpy(directory, path); *strrchr(directory, '/') = 0;
        e = posix_spawn_file_actions_addchdir_np(&actions, directory[0] ? directory : "/");
    }
    if (!e) {
        // One process-wide lock covers lookup/register/spawn/restore for BOTH
        // capture modes. Use an UNUSED slot; never displace an existing right.
        pthread_mutex_lock(&spawn_registration_lock);
        mach_port_array_t original = NULL; mach_msg_type_number_t count = 0;
        kern_return_t k = mach_ports_lookup(mach_task_self(), &original, &count);
        mach_port_t temporary[TASK_PORT_REGISTER_MAX] = {0};
        unsigned slot = 0;
        if (k || count > TASK_PORT_REGISTER_MAX) e = EIO;
        if (!e) {
            for (unsigned i = 0; i < count; ++i) temporary[i] = original[i];
            while (slot < TASK_PORT_REGISTER_MAX && temporary[slot]) ++slot;
            if (slot == TASK_PORT_REGISTER_MAX) e = ENOSPC;
        }
        if (!e) {
            temporary[slot] = c->checkin;
            if (mach_ports_register(mach_task_self(), temporary, TASK_PORT_REGISTER_MAX)) e = EIO;
            else {
                size_t n = 0; while (env[n]) ++n;
                char **child_env = calloc(n + 2, sizeof(*child_env));
                if (!child_env) e = ENOMEM;
                else {
                    char key[64]; snprintf(key, sizeof(key), "BIGSURF_CAPTURE_PORT_SLOT=%u", slot);
                    size_t j = 0;
                    for (size_t i = 0; i < n; ++i)
                        if (strncmp(env[i], "BIGSURF_CAPTURE_PORT_SLOT=", 26)) child_env[j++] = env[i];
                    child_env[j] = key;
                    pid_t pid;
                    e = posix_spawn(&pid, path, &actions, &attr, argv, child_env);
                    if (!e) c->expected_peer = pid;
                    free(child_env);
                }
            }
            if (mach_ports_register(mach_task_self(), original, count)) {
                    fprintf(stderr, "capture: restoring parent registered ports failed\n");
                    if (c->expected_peer > 0) { kill(c->expected_peer, SIGKILL); waitpid(c->expected_peer, NULL, WNOHANG); c->expected_peer = 0; }
                e = EIO;
            }
        }
        drop_registered(original, count);
        pthread_mutex_unlock(&spawn_registration_lock);
    }
    posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attr);
    if (e) { errno = e; return -1; } return c->expected_peer;
}
int bva_capture_parent_connect(bva_capture_channel *c, double deadline)
{
    c->peer = receive_right(c->checkin, c->expected_peer, CHECKIN, 0, deadline);
    if (!c->peer) return -1;
    return send_right(c->peer, c->checkin, ACCEPT, 0, deadline);
}
int bva_capture_child_connect(bva_capture_channel *c, double deadline)
{
    memset(c, 0, sizeof(*c)); c->expected_peer = getppid();
    const char *key = getenv("BIGSURF_CAPTURE_PORT_SLOT");
    if (!key || key[0] < '0' || key[0] >= '0' + TASK_PORT_REGISTER_MAX || key[1]) { errno = EINVAL; return -1; }
    unsigned slot = (unsigned)(key[0] - '0');
    mach_port_array_t ports = NULL; mach_msg_type_number_t count = 0;
    if (mach_ports_lookup(mach_task_self(), &ports, &count)) { errno = EIO; return -1; }
    if (slot >= count || !MACH_PORT_VALID(ports[slot])) { drop_registered(ports, count); errno = EPROTO; return -1; }
    mach_port_t checkin = ports[slot]; ports[slot] = MACH_PORT_NULL;
    // Preserve every unrelated inherited registration. Clear only our slot
    // before any VA/encoder initialization. The original bootstrap is untouched.
    int result = mach_ports_register(mach_task_self(), ports, count) ? -1 : 0;
    drop_registered(ports, count);
    if (!result) result = receive_port(&c->incoming);
    if (!result) result = send_right(checkin, c->incoming, CHECKIN, 0, deadline);
    mach_port_deallocate(mach_task_self(), checkin);
    if (result) { if (!errno) errno = EIO; return -1; }
    mach_port_t accepted = receive_right(c->incoming, c->expected_peer, ACCEPT, 0, deadline);
    if (!accepted) return -1;
    mach_port_deallocate(mach_task_self(), accepted);
    return 0;
}
int bva_capture_send_surface(bva_capture_channel *c, IOSurfaceRef surface, unsigned sequence, double deadline)
{
    mach_port_t right = IOSurfaceCreateMachPort(surface);
    if (!MACH_PORT_VALID(right)) { errno = EIO; return -1; }
    int result = send_right(c->peer, right, SURFACE, sequence, deadline);
    mach_port_deallocate(mach_task_self(), right); /* Queue/receiver owns its copy. */
    return result;
}
IOSurfaceRef bva_capture_receive_surface(bva_capture_channel *c, unsigned sequence, double deadline, mach_port_t *owned_right)
{
    *owned_right = MACH_PORT_NULL;
    mach_port_t right = receive_right(c->incoming, c->expected_peer, SURFACE, sequence, deadline);
    if (!right) return NULL;
    IOSurfaceRef surface = IOSurfaceLookupFromMachPort(right);
    if (!surface) { mach_port_deallocate(mach_task_self(), right); errno = ENOENT; }
    else *owned_right = right;
    return surface;
}
void bva_capture_channel_close(bva_capture_channel *c)
{
    if (c->checkin) {
        mach_port_deallocate(mach_task_self(), c->checkin);
        mach_port_mod_refs(mach_task_self(), c->checkin, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    if (c->incoming) {
        mach_port_deallocate(mach_task_self(), c->incoming);
        mach_port_mod_refs(mach_task_self(), c->incoming, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    if (c->peer) mach_port_deallocate(mach_task_self(), c->peer);
    memset(c, 0, sizeof(*c));
}
int bva_capture_wait(pid_t pid, int *code, int *signaled)
{
    int status; pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
    if (result != pid) return -1;
    *signaled = WIFSIGNALED(status);
    *code = *signaled ? WTERMSIG(status) : WEXITSTATUS(status);
    return 0;
}
