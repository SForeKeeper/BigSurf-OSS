/* bsxe-xe transport over the host fake (built only with BSXE_WITH_FAKE). */
#include "../xetool/bsxe_io.h"

#include <errno.h>
#include <stdlib.h>

#include "fake_xe.h"

struct io_fake {
    struct bsxe_io base;
    struct fake_xe *x;
};

static int fake_ioctl(struct bsxe_io *io, unsigned long cmd, void *arg)
{
    return fake_xe_ioctl(((struct io_fake *)io)->x, cmd, arg);
}

static uint64_t fake_now_ns(struct bsxe_io *io)
{
    return fake_xe_now(((struct io_fake *)io)->x);
}

static int fake_stats(struct bsxe_io *io, struct bsxe_stats *out)
{
    fake_xe_stats(((struct io_fake *)io)->x, out);
    return 0;
}

static void fake_sleep_ms(struct bsxe_io *io, unsigned ms)
{
    fake_xe_advance(((struct io_fake *)io)->x, (uint64_t)ms * 1000000ull);
}

static void fake_close(struct bsxe_io *io)
{
    struct io_fake *self = (struct io_fake *)io;
    fake_xe_free(self->x);
    free(self);
}

static const struct bsxe_io_ops fake_ops = {
    .name = "fake", .ioctl = fake_ioctl, .now_ns = fake_now_ns, .stats = fake_stats, .sleep_ms = fake_sleep_ms,
    .close = fake_close,
};

int bsxe_io_open_fake(const char *spec, struct bsxe_io **out, char *err, size_t errlen)
{
    struct fake_xe_opts opts;
    int rc = fake_xe_parse(spec, &opts, err, errlen);
    if (rc)
        return rc;
    struct io_fake *self = calloc(1, sizeof(*self));
    if (!self)
        return ENOMEM;
    self->x = fake_xe_new(&opts);
    if (!self->x) {
        free(self);
        return ENOMEM;
    }
    rc = fake_xe_open(self->x);
    if (rc) {
        fake_xe_free(self->x);
        free(self);
        return rc;
    }
    self->base.ops = &fake_ops;
    *out = &self->base;
    return 0;
}
