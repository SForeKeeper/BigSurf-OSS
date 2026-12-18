/* SPDX-License-Identifier: MIT */
/*
 * A57 (#97 stage 6 panic): LinuxKPI kobject lifetimes over the
 * sysctl tree, run by ../../run_host.py against a fork-xe.py work copy of linux_kobject.c and linux/sysfs.h
 * (E-LKPI-KOBJ-REF, E-LKPI-SYSFS-OID) and, as the control, against the pristine text.
 *
 *   engines-unwind  xe_hw_engine_class_sysfs.c's tree gt0/engines/<class>/.defaults with two classes, built and
 *                   then unwound in xe's devm order (LIFO: engines first, then each class's .defaults and class);
 *                   every oid freed exactly once, none used after its free, every kobject released exactly once,
 *                   and engines kept until its last child is gone. Fails on the pristine text (double free).
 *   add-fail        kobject_init_and_add whose default attribute cannot be created: the error path removes the
 *                   directory, the put does not remove it again, no parent reference is left. Fails on the
 *                   pristine text (the oid is removed twice).
 *   never-added     a cdev-style kobject (parent set by hand, its release puts the parent itself): the release
 *                   takes no second parent reference off. Passes on both texts.
 *   kset-child      a kobject joined to a kset: parent = the kset's kobject; kset and root references come back.
 *   freq-throttle   #109 (PLAN-gpu-power.md 3.6): xe_gt_freq_init's shape once SLPC runs: gt0/freq0 from
 *                   kobject_create_and_add, its files, the named group "throttle" (xe_gt_throttle_init), unwound in
 *                   devm order (sysfs_remove_group, then freq_fini: files and kobject_put); every oid freed once,
 *                   gt0 and the root references back.
 *
 * Prints {"PASS": n, "FAIL": n, "cases": {...}} and exits 0 when no case failed.
 */
#ifndef BSXE_KOBJ_SRC
#define BSXE_KOBJ_SRC "../../../../vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_kobject.c"
#endif
#include BSXE_KOBJ_SRC

/* ---- the sysctl fake (tree rules of shim/nullmoth/bsdcompat/src/nmx_sysctl.c) ------------------------------- */

#define MAX_OIDS 128
static struct sysctl_oid *g_oids[MAX_OIDS];
static int g_noids;
static int g_double_free;      /* remove of an oid already freed */
static int g_freed_use;        /* add under / remove from a freed oid */
static const char *g_fail_name; /* kobj_fake_add returns NULL for this name */
static struct sysctl_oid_list g_top;

struct sysctl_oid *
kobj_fake_add(struct sysctl_oid_list *parent, const char *name, int kind, void *arg1, intptr_t arg2)
{
	struct sysctl_oid *o;

	if (parent->owner != NULL && parent->owner->frees != 0) {
		g_freed_use++;
		return (NULL);
	}
	if (g_fail_name != NULL && strcmp(name, g_fail_name) == 0)
		return (NULL);
	if (g_noids == MAX_OIDS)
		abort();
	o = calloc(1, sizeof(*o));
	o->oid_name = strdup(name);
	o->oid_kind = kind;
	o->oid_arg1 = arg1;
	o->oid_arg2 = arg2;
	o->oid_children.owner = o;
	o->oid_parent = parent;
	o->oid_next = parent->first;
	parent->first = o;
	g_oids[g_noids++] = o;
	return (o);
}

static void
fake_unlink(struct sysctl_oid *o)
{
	struct sysctl_oid **pp;

	if (o->oid_parent == NULL)
		return;
	for (pp = &o->oid_parent->first; *pp != NULL; pp = &(*pp)->oid_next)
		if (*pp == o) {
			*pp = o->oid_next;
			break;
		}
	o->oid_parent = NULL;
}

static void
fake_remove(struct sysctl_oid *o, int del, int recurse)
{
	struct sysctl_oid *c;

	if (o->frees != 0) {
		g_double_free++;
		o->frees++;
		return;
	}
	if ((o->oid_kind & CTLTYPE) == CTLTYPE_NODE && recurse) {
		while ((c = o->oid_children.first) != NULL) {
			o->oid_children.first = c->oid_next;
			c->oid_parent = NULL;
			fake_remove(c, del, recurse);
		}
	}
	fake_unlink(o);
	if (del)
		o->frees++;
}

int
sysctl_remove_oid(struct sysctl_oid *oidp, int del, int recurse)
{
	if (oidp == NULL)
		return (EINVAL);
	fake_remove(oidp, del, recurse);
	return (0);
}

int
sysctl_remove_name(struct sysctl_oid *parent, const char *name, int del, int recurse)
{
	struct sysctl_oid *o;

	if (parent->frees != 0) {
		g_freed_use++;
		return (ENOENT);
	}
	SYSCTL_FOREACH(o, &parent->oid_children)
		if (strcmp(o->oid_name, name) == 0) {
			fake_remove(o, del, recurse);
			return (0);
		}
	return (ENOENT);
}

/* ---- test objects ------------------------------------------------------------------------------------------ */

struct tobj {
	struct kobject kobj;
	int *released;
};

static void
tobj_release(struct kobject *kobj)
{
	struct tobj *t = container_of(kobj, struct tobj, kobj);

	(*t->released)++;
	free(t);
}

static const struct kobj_type tobj_type = { .release = tobj_release };

static struct kobject *
tobj_new(int *released, const struct kobj_type *type)
{
	struct tobj *t = calloc(1, sizeof(*t));

	t->released = released;
	kobject_init(&t->kobj, type);
	return (&t->kobj);
}

/* linux_root_device / linux_class_root: kobject_init'd, oid made directly, never put to zero */
static struct kobject g_root;

static void
case_begin(void)
{
	g_noids = 0;
	g_double_free = g_freed_use = 0;
	g_fail_name = NULL;
	g_top.first = NULL;
	g_top.owner = NULL;
	memset(&g_root, 0, sizeof(g_root));
	kobject_init(&g_root, NULL);
	g_root.name = strdup("device");
	g_root.oidp = kobj_fake_add(&g_top, "device", CTLTYPE_NODE, NULL, 0);
}

/* every oid but the root freed exactly once; frees the fake's memory */
static int
case_end(const char *name, int ok, const char *why)
{
	int i, bad_frees = 0;

	for (i = 0; i < g_noids; i++) {
		if (g_oids[i] != g_root.oidp && g_oids[i]->frees != 1)
			bad_frees++;
		free((void *)(uintptr_t)g_oids[i]->oid_name);
		free(g_oids[i]);
	}
	free(g_root.name);
	if (g_double_free || g_freed_use || bad_frees)
		ok = 0;
	if (!ok)
		fprintf(stderr, "%s: FAIL (%s) double_free=%d freed_use=%d oids_not_freed_once=%d of %d\n", name,
		    why ? why : "checks", g_double_free, g_freed_use, bad_frees, g_noids - 1);
	return (ok);
}

/* ---- cases ------------------------------------------------------------------------------------------------- */

static struct attribute a_job = { .name = "job_timeout_ms" };
static struct attribute a_slice = { .name = "timeslice_duration_us" };
static const struct attribute *files[] = { &a_job, &a_slice, NULL };
static const struct attribute *defaults[] = { &a_job, &a_slice, NULL };

enum { DEVM_MAX = 16 };
struct devm { void (*fn)(void *); void *arg; };

static void class_fini(void *arg) { kobject_put(arg); }                 /* kobj_xe_hw_engine_class_fini */
static void defaults_fini(void *arg)                                     /* hw_engine_class_defaults_fini */
{
	sysfs_remove_files(arg, defaults);
	kobject_put(arg);
}
static void engines_fini(void *arg) { kobject_put(arg); }               /* hw_engine_class_sysfs_fini */

static int
case_engines_unwind(void)
{
	static const char *names[] = { "rcs", "bcs" };
	int rel_gt = 0, rel_eng = 0, rel_cls[2] = { 0 }, rel_def[2] = { 0 };
	struct kobject *gt, *engines, *cls, *def;
	struct devm devm[DEVM_MAX];
	int n = 0, ok = 1, kept = 1, i;
	const char *why = NULL;

	case_begin();
	gt = tobj_new(&rel_gt, &tobj_type);                                  /* xe_gt_sysfs: gt0 under the device */
	ok &= kobject_add(gt, &g_root, "gt%d", 0) == 0;
	engines = tobj_new(&rel_eng, &tobj_type);                            /* xe_hw_engine_class_sysfs_init */
	ok &= kobject_add(engines, gt, "engines") == 0;
	for (i = 0; i < 2; i++) {
		cls = tobj_new(&rel_cls[i], &tobj_type);                         /* kobj_xe_hw_engine_class */
		ok &= kobject_add(cls, engines, "%s", names[i]) == 0;
		devm[n++] = (struct devm){ class_fini, cls };
		def = tobj_new(&rel_def[i], &tobj_type);                         /* xe_add_hw_engine_class_defaults */
		ok &= kobject_add(def, cls, "%s", ".defaults") == 0;
		ok &= sysfs_create_files(def, defaults) == 0;
		devm[n++] = (struct devm){ defaults_fini, def };
		ok &= sysfs_create_files(cls, files) == 0;
	}
	devm[n++] = (struct devm){ engines_fini, engines };                  /* registered last: runs first */
	if (!ok)
		why = "build";
	while (n > 0) {                                                       /* lkpi_devres_release_free_list */
		n--;
		devm[n].fn(devm[n].arg);
		if (n > 0 && rel_eng != 0)
			kept = 0;                                                    /* engines went with children left */
	}
	if (!kept && why == NULL)
		why = "engines released before its children";
	kobject_put(gt);
	if (rel_gt != 1 || rel_eng != 1 || rel_cls[0] != 1 || rel_cls[1] != 1 || rel_def[0] != 1 || rel_def[1] != 1) {
		ok = 0;
		why = why ? why : "a kobject not released exactly once";
	}
	if (g_root.kref.refcount != 1 || g_root.oidp->oid_children.first != NULL) {
		ok = 0;
		why = why ? why : "root reference or oid left";
	}
	return (case_end("engines-unwind", ok && kept, why));
}

static struct attribute a_good = { .name = "good" };
static struct attribute a_bad = { .name = "bad" };
static struct attribute *bad_attrs[] = { &a_good, &a_bad, NULL };
static const struct kobj_type tobj_bad_type = { .release = tobj_release, .default_attrs = bad_attrs };

static int
case_add_fail(void)
{
	int rel = 0, ok = 1;
	struct kobject *k;

	case_begin();
	g_fail_name = "bad";
	k = calloc(1, sizeof(struct tobj));
	((struct tobj *)(void *)k)->released = &rel;
	ok &= kobject_init_and_add(k, &tobj_bad_type, &g_root, "x") != 0;
	ok &= g_root.kref.refcount == 1;                                     /* a failed add holds no parent */
	kobject_put(k);
	ok &= rel == 1 && g_root.kref.refcount == 1;
	return (case_end("add-fail", ok, NULL));
}

/* linux_cdev_release: never added, the release puts the parent reference cdev_add took */
static void
cdev_like_release(struct kobject *kobj)
{
	struct kobject *parent = kobj->parent;

	tobj_release(kobj);
	kobject_put(parent);
}
static const struct kobj_type cdev_like_type = { .release = cdev_like_release };

static int
case_never_added(void)
{
	int rel_dev = 0, rel_cdev = 0, ok = 1;
	struct kobject *dev, *cdev;

	case_begin();
	dev = tobj_new(&rel_dev, &tobj_type);
	ok &= kobject_add(dev, &g_root, "card0") == 0;
	cdev = tobj_new(&rel_cdev, &cdev_like_type);
	cdev->parent = kobject_get(dev);                                     /* cdev_add */
	kobject_put(cdev);
	ok &= rel_cdev == 1 && rel_dev == 0 && dev->kref.refcount == 1;
	kobject_put(dev);
	ok &= rel_dev == 1 && g_root.kref.refcount == 1;
	return (case_end("never-added", ok, NULL));
}

static int
case_kset_child(void)
{
	int rel = 0, ok = 1;
	struct kset *ks;
	struct kobject *k;

	case_begin();
	ks = kset_create_and_add("ks", NULL, &g_root);
	ok &= ks != NULL;
	k = tobj_new(&rel, &tobj_type);
	k->kset = ks;
	ok &= ks != NULL && kobject_add(k, NULL, "child") == 0 && k->parent == &ks->kobj;
	kobject_put(k);
	ok &= rel == 1;
	if (ks != NULL)
		ok &= ks->kobj.kref.refcount == 1;
	kset_unregister(ks);
	ok &= g_root.kref.refcount == 1;
	return (case_end("kset-child", ok, NULL));
}

/* #109: xe_gt_freq.c freq_attrs and xe_gt_throttle.c throttle_attrs (names as in 6.14) */
static struct attribute f_act = { .name = "act_freq" }, f_cur = { .name = "cur_freq" }, f_rp0 = { .name = "rp0_freq" },
	f_rpa = { .name = "rpa_freq" }, f_rpe = { .name = "rpe_freq" }, f_rpn = { .name = "rpn_freq" },
	f_min = { .name = "min_freq" }, f_max = { .name = "max_freq" };
static const struct attribute *freq_attrs[] = { &f_act, &f_cur, &f_rp0, &f_rpa, &f_rpe, &f_rpn, &f_min, &f_max, NULL };
static struct attribute t_status = { .name = "status" }, t_pl1 = { .name = "reason_pl1" },
	t_pl2 = { .name = "reason_pl2" }, t_thermal = { .name = "reason_thermal" };
static struct attribute *throttle_attrs[] = { &t_status, &t_pl1, &t_pl2, &t_thermal, NULL };
static const struct attribute_group throttle_group = { .name = "throttle", .attrs = throttle_attrs };

static void freq_fini(void *arg)                                         /* xe_gt_freq.c freq_fini */
{
	sysfs_remove_files(arg, freq_attrs);
	kobject_put(arg);
}
static void throttle_fini(void *arg) { sysfs_remove_group(arg, &throttle_group); }  /* gt_throttle_sysfs_fini */

static int
case_freq_throttle(void)
{
	int rel_gt = 0, ok = 1, n = 0;
	struct kobject *gt, *freq;
	struct devm devm[DEVM_MAX];
	const char *why = NULL;

	case_begin();
	gt = tobj_new(&rel_gt, &tobj_type);                                  /* xe_gt_sysfs: gt0 under the device */
	ok &= kobject_add(gt, &g_root, "gt%d", 0) == 0;
	freq = kobject_create_and_add("freq0", gt);                           /* xe_gt_freq_init */
	ok &= freq != NULL;
	if (freq != NULL) {
		ok &= sysfs_create_files(freq, freq_attrs) == 0;
		devm[n++] = (struct devm){ freq_fini, freq };
		ok &= sysfs_create_group(freq, &throttle_group) == 0;           /* xe_gt_throttle_init */
		devm[n++] = (struct devm){ throttle_fini, freq };
	}
	if (!ok)
		why = "build";
	while (n > 0) {                                                       /* lkpi_devres_release_free_list */
		n--;
		devm[n].fn(devm[n].arg);
	}
	ok &= gt->kref.refcount == 1;                                         /* freq0's parent reference came back */
	kobject_put(gt);
	if (rel_gt != 1) {
		ok = 0;
		why = why ? why : "gt0 not released exactly once";
	}
	if (g_root.kref.refcount != 1 || g_root.oidp->oid_children.first != NULL) {
		ok = 0;
		why = why ? why : "root reference or oid left";
	}
	return (case_end("freq-throttle", ok, why));
}

int
main(void)
{
	static const struct { const char *name; int (*fn)(void); } cases[] = {
		{ "engines-unwind", case_engines_unwind },
		{ "add-fail", case_add_fail },
		{ "never-added", case_never_added },
		{ "kset-child", case_kset_child },
		{ "freq-throttle", case_freq_throttle },
	};
	int pass = 0, fail = 0;
	size_t i;

	printf("{\"cases\": {");
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		int ok = cases[i].fn();

		ok ? pass++ : fail++;
		printf("%s\"%s\": \"%s\"", i ? ", " : "", cases[i].name, ok ? "pass" : "fail");
	}
	printf("}, \"PASS\": %d, \"FAIL\": %d}\n", pass, fail);
	return (fail != 0);
}
