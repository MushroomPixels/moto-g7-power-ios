/*
 * PC test of the per-process gate's matching (om_gate.c, OM_GATE_CORE_ONLY):
 * exact names, "prefix.*" entries, separators, refusals.
 *   cc -O1 -Wall -Wextra -Werror -I tools/oceanmetal tools/oceanmetal/gate-host.c
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stddef.h>
#define OM_GATE_CORE_ONLY 1
#include "om_gate.c"

static int fails, n;

static void
expect(const char *what, int got, int want)
{
	n++;
	if (got != want) {
		fails++;
		printf("  WRONG: %s: %d, expected %d\n", what, got, want);
	}
}

static int
entry(const char *e, const char *name)
{
	return og_entry_match(e, og_strlen(e), name);
}

static int
list(const char *l, const char *a, const char *b)
{
	size_t len = 0;
	return og_list_match(l, a, b, &len) != NULL;
}

int
main(void)
{
	expect("exact", entry("com.ocean.mtl-app", "com.ocean.mtl-app"), 1);
	expect("exact, longer name", entry("com.ocean.mtl", "com.ocean.mtl-app"), 0);
	expect("exact, shorter name", entry("com.ocean.mtl-app", "com.ocean.mtl"), 0);
	expect("program name", entry("mtl-app", "mtl-app"), 1);
	expect("prefix", entry("com.example.*", "com.example.game"), 1);
	expect("prefix is not the bare stem", entry("com.example.*", "com.example"), 0);
	expect("prefix needs the dot", entry("com.example.*", "com.examplegame"), 0);
	expect("prefix, empty rest", entry("com.example.*", "com.example."), 0);
	expect("star alone", entry("*", "backboardd"), 0);
	expect("nil name", entry("mtl-app", NULL), 0);
	expect("empty name", entry("mtl-app", ""), 0);
	expect("empty entry", og_entry_match("", 0, "mtl-app"), 0);
	expect("list: second of three (spaces)", list("a.b mtl-app c.d", NULL, "mtl-app"), 1);
	expect("list: commas and colons", list("x,com.ocean.demo:y", "com.ocean.demo", "demo"), 1);
	expect("list: by bundle id", list("com.ocean.demo", "com.ocean.demo", "Demo"), 1);
	expect("list: by program", list("Demo", "com.ocean.demo", "Demo"), 1);
	expect("list: none", list("a b c", "com.ocean.demo", "Demo"), 0);
	expect("list: substring only", list("mtl-app2 xmtl-app", NULL, "mtl-app"), 0);
	expect("list: empty", list("", "a", "b"), 0);
	expect("list: separators only", list(" ,: ", "a", "b"), 0);
	expect("list: NULL", list(NULL, "a", "b"), 0);
	expect("list: prefix entry", list("com.ocean.*", "com.ocean.demo", "Demo"), 1);
	expect("list: star refused", list("*", "com.ocean.demo", "Demo"), 0);
	printf("gate (om_gate.c): %d of %d checks right%s\n", n - fails, n, fails ? ": FAILED" : "");
	return fails != 0;
}
