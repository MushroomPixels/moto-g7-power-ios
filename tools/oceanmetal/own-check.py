#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Static Cocoa ownership check of the OceanMetal test clients (check.sh).

Flags a variable that is released (msg_v(X, "release"), objc_release(X),
CFRelease(X)) in a function where every value it was given came from a +0
message: a selector whose first word is not alloc / new / copy /
mutableCopy / init (Cocoa naming rules), with no objc_retain / "retain" of
it in that function. Out-parameters of helpers are followed one level:
a helper that does `*p = msg_id(.., "commandBuffer")` makes `helper(.., &x)`
a +0 assignment of x. Boot 110's M11 crash (objc_release of a freed command
buffer when the test's autorelease pool drained) is the pattern caught.

Heuristic and per function: it does not follow values through structs,
arrays or returns, so silence is not proof; a hit is a real over-release
unless the variable was retained some way it does not see.

  own-check.py FILE...      exit 1 on a finding
  own-check.py --self-test
"""
import re
import sys

OWNING = re.compile(r'^(alloc|new|copy|mutableCopy|init)([A-Z:_]|$)')
FUNC = re.compile(r'^(?:static |int |void |id |[A-Za-z_]\w* )[\w \t\*\n]*?\b([A-Za-z_]\w*)\s*\(([^;{}()]*)\)\s*\{', re.M)
# X = <call>( ... "sel" ...   /  X = ((...)objc_msgSend)(..., S("sel") ...
ASSIGN = re.compile(r'(?<![\w.>])(\*?)([A-Za-z_]\w*)\s*=\s*(?!=)([^;]*);')
SEL_STR = re.compile(r'"([A-Za-z_][\w:]*)"')
RELEASE = re.compile(r'msg_v\(\s*([A-Za-z_]\w*)\s*,\s*"(?:release|autorelease)"\s*\)|'
                     r'\bobjc_release\(\s*([A-Za-z_]\w*)\s*\)|\bCFRelease\(\s*\(?[\w ]*\)?\s*([A-Za-z_]\w*)\s*\)')


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), s, flags=re.S)
    return re.sub(r'//[^\n]*', '', s)


def functions(src):
    for m in FUNC.finditer(src):
        i, depth = m.end(), 1
        while i < len(src) and depth:
            depth += {'{': 1, '}': -1}.get(src[i], 0)
            i += 1
        yield m.group(1), m.group(2), src[m.end():i - 1], src.count('\n', 0, m.start()) + 1


def classify(rhs):
    """'+1', '+0', 'nil' or None (not a message send we understand) of an assignment's value"""
    rhs = re.sub(r'\b(OCEAN_)?CFSTR\(\s*"[^"]*"\s*\)', 'STR', rhs)    # string arguments, not selectors
    if re.fullmatch(r'\s*(NULL|0|nil)\s*', rhs):
        return 'nil'
    if re.search(r'\bobjc_retain\(|"retain"|\bCFRetain\(', rhs):
        return '+1'
    if 'msg' not in rhs and 'objc_msgSend' not in rhs:
        return '+1' if re.search(r'\b\w*_?(create|Create|copy|Copy)\w*\(', rhs) else None
    sels = SEL_STR.findall(rhs)
    if not sels:
        return None
    # nested sends: the outermost selector is the last string literal of the outermost call;
    # msg_id(msg_id(C, "alloc"), "init") -> "init". Use the last selector-looking literal.
    return '+1' if OWNING.match(sels[-1]) else '+0'


def out_params(src):
    """helper name -> set of argument positions assigned a +0 value through *param"""
    res = {}
    for name, params, body, _ in functions(src):
        names = [re.findall(r'\w+', p)[-1] if re.findall(r'\w+', p) else '' for p in params.split(',')]
        for star, var, rhs in ASSIGN.findall(body):
            if star and var in names and classify(rhs) == '+0':
                res.setdefault(name, set()).add(names.index(var))
    return res


def check(path, src):
    src = strip_comments(src)
    outs = out_params(src)
    found = []
    for name, _params, body, line in functions(src):
        kinds = {}
        for star, var, rhs in ASSIGN.findall(body):
            if star:
                continue
            k = classify(rhs)
            kinds.setdefault(var, set()).add(k if k else '?')
        for helper, pos in outs.items():
            for m in re.finditer(r'\b' + helper + r'\(([^;]*?)\)', body):
                args = [a.strip() for a in m.group(1).split(',')]
                for p in pos:
                    if p < len(args) and re.fullmatch(r'&\s*\w+', args[p]):
                        kinds.setdefault(args[p][1:].strip(), set()).add('+0')
        for m in RELEASE.finditer(body):
            var = next(g for g in m.groups() if g)
            k = kinds.get(var)
            if k and k - {'nil'} == {'+0'} and not re.search(r'objc_retain\(\s*' + var + r'\s*\)|msg_id\(\s*' + var +
                                              r'\s*,\s*"retain"\)|CFRetain\(\s*' + var + r'\s*\)', body):
                ln = line + body.count('\n', 0, m.start())
                found.append(f'{path}:{ln}: {name}: {var} holds only +0 (autoreleased or borrowed) '
                             f'objects but is released: over-release')
    return found


SELF_TEST = r'''
static id
begin(id q, id *cb)
{
	*cb = msg_id(q, "commandBuffer"); return msg_id(*cb, "computeCommandEncoder"); }
static void bad(id dev, id q) {
	id cb;
	id enc = begin(q, &cb);
	id b = msg_id(dev, "newBufferWithLength:options:");
	id d = msg_id(q, "device");
	id fn = msg_id_id(dev, "newFunctionWithName:", OCEAN_CFSTR("frag"));
	id c2 = NULL;
	enc = begin(q, &c2);
	msg_v(cb, "release");
	msg_v(b, "release");
	objc_release(d);
	objc_release(fn);
	msg_v(c2, "release");
}
static void good(id dev, id q) {
	id cb = objc_retain(msg_id(q, "commandBuffer"));
	id sd = msg_id(msg_id((id)objc_getClass("MTLSamplerDescriptor"), "alloc"), "init");
	id c = msg_id(dev, "copyFoo");
	msg_v(cb, "release");
	msg_v(sd, "release");
	msg_v(c, "release");
}
'''


def main(argv):
    if argv[1:] == ['--self-test']:
        f = check('self-test.c', SELF_TEST)
        want = {('bad', 'cb'), ('bad', 'd'), ('bad', 'c2')}
        got = {(x.split(': ')[1], x.split(': ')[2].split()[0]) for x in f}
        if got != want:
            print('own-check.py self-test: FAILED, got', sorted(got), 'want', sorted(want))
            return 1
        print('own-check.py self-test: ok (catches a released commandBuffer and a released +0 getter)')
        return 0
    found = []
    for p in argv[1:]:
        with open(p, encoding='utf-8') as fh:
            found += check(p, fh.read())
    for f in found:
        print(f)
    print(f'own-check.py: {len(argv) - 1} files, {len(found)} over-releases' + (': FAILED' if found else ': ok'))
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
