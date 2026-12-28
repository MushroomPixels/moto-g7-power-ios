/*
 * PC test of the crash guard's decision (om_guard.c og_decide and its record
 * format), run by check.sh: a boot with two crashing backboardd starts must
 * disable the driver at the third, a kickstart by ocean-devload must not count,
 * a good start must clear the record, a new boot must forget it.
 *   cc -I tools/oceanmetal tools/oceanmetal/guard-host.c && ./a.out
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define OM_GUARD_CORE_ONLY
#include "om_guard.c"

static int fails;

static void
expect(int cond, const char *what)
{
	printf("%s %s\n", cond ? "  ok  " : "  FAIL", what);
	fails += !cond;
}

/* write the record and read it back, as the file round trip does */
static void
roundtrip(struct og_state *s)
{
	char b[160];
	og_format(b, s);
	memset(s, 0x55, sizeof(*s));
	og_parse(b, s);
}

int
main(void)
{
	struct og_state s;
	uint32_t prev, none[1] = { 0 };
	const uint64_t boot = 1798416000, boot2 = 1798419999;
	memset(&s, 0, sizeof(s));
	og_parse("", &s);       /* no file */

	int r = og_decide(&s, boot, 101, none, 0, 2, &prev);
	expect(r == OG_ALLOW && s.armed == 101 && s.fails == 0, "first start: allowed, armed");
	roundtrip(&s);
	expect(s.boot == boot && s.armed == 101, "record round trip");

	/* ocean-devload kickstarts pid 101 */
	uint32_t kicked[2];
	int nk = og_kicked("boot=1798419999 pid=101\n", boot, kicked, 2);
	expect(nk == 0, "kick marker of another boot ignored (pids repeat across boots)");
	nk = og_kicked("boot=1798416000 pid=101\n", boot, kicked, 2);
	expect(nk == 1 && kicked[0] == 101, "kick marker of this boot parsed");
	r = og_decide(&s, boot, 102, kicked, nk, 2, &prev);
	expect(r == OG_ALLOW_EXCUSED && prev == 101 && s.fails == 0 && s.armed == 102, "kickstarted start: not a failure");
	roundtrip(&s);

	/* 102 crashes, 103 crashes */
	r = og_decide(&s, boot, 103, kicked, nk, 2, &prev);
	expect(r == OG_ALLOW_FAILED && prev == 102 && s.fails == 1 && s.armed == 103, "crash 1: counted, still allowed");
	roundtrip(&s);
	r = og_decide(&s, boot, 104, kicked, nk, 2, &prev);
	expect(r == OG_DISABLE && s.fails == 2 && s.armed == 0, "crash 2: driver disabled");
	roundtrip(&s);
	r = og_decide(&s, boot, 105, kicked, nk, 2, &prev);
	expect(r == OG_DISABLE && s.fails == 2 && prev == 0, "later starts on the same boot stay disabled (software UI)");

	/* next boot */
	roundtrip(&s);
	r = og_decide(&s, boot2, 201, none, 0, 2, &prev);
	expect(r == OG_ALLOW && s.fails == 0 && s.armed == 201, "new boot: record forgotten");

	/* good start clears (what guard_commit writes), then a later crash is failure 1 again */
	s.armed = 0;
	s.fails = 0;
	s.cleared = 30;
	roundtrip(&s);
	r = og_decide(&s, boot2, 202, none, 0, 2, &prev);
	expect(r == OG_ALLOW && s.fails == 0 && s.armed == 202 && s.cleared == 30, "after a cleared start: no failure");

	/* parser corners */
	nk = og_parse_pids("pid=7 pid=8 xpid=9 pid=", kicked, 2);
	expect(nk == 2 && kicked[0] == 7 && kicked[1] == 8, "kick marker with two pids, junk ignored");
	og_parse("boot=5 fails=1 armed=9 cleared=0\n", &s);
	expect(s.boot == 5 && s.fails == 1 && s.armed == 9, "record parse");
	r = og_decide(&s, 5, 10, none, 0, 1, &prev);
	expect(r == OG_DISABLE, "limit 1: the first crash disables");

	printf(fails ? "guard-host: %d FAILED\n" : "guard-host: all passed\n", fails);
	return fails != 0;
}
