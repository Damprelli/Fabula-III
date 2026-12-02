"""Validate work/ptbr/out/*.jsonl against in/. Usage: python ptbr_check.py [NNN ...]"""
import json, re, sys, glob, os
W = os.path.join(os.path.dirname(__file__), '..', '..', 'work', 'ptbr')
TOK = re.compile(r'%[A-Za-z_0-9]+%|%\d|<[^>\s]*(?:img|/?s\d|/?b|/?i)>|\n')
def check(n):
    src = [json.loads(l) for l in open(f'{W}/in/{n}.jsonl', encoding='utf-8')]
    p = f'{W}/out/{n}.jsonl'
    if not os.path.exists(p): return [f'{n}: missing']
    errs = []
    try: out = [json.loads(l) for l in open(p, encoding='utf-8') if l.strip()]
    except Exception as e: return [f'{n}: bad json {e}']
    om = {o['k']: o.get('t') for o in out}
    for s in src:
        t = om.get(s['k'])
        if not isinstance(t, str) or not t.strip(): errs.append(f"{n}: k={s['k']} missing"); continue
        if sorted(TOK.findall(s['s'])) != sorted(TOK.findall(t)):
            errs.append(f"{n}: k={s['k']} tokens {TOK.findall(s['s'])} -> {TOK.findall(t)}")
    return errs
names = sys.argv[1:] or sorted(os.path.basename(x)[:-6] for x in glob.glob(f'{W}/in/*.jsonl'))
allerr = [e for n in names for e in check(n)]
print('\n'.join(allerr[:200]) or 'OK'); print(len(allerr), 'errors in', len(names), 'files')
