"""Build pt-BR book.babel from work/ptbr/out/*.jsonl and install it over ru-ru.
usage: ptbr_build.py [--install]   (original backed up to work/ptbr/orig_ru-ru_book.babel)"""
import json, glob, os, shutil, sys
from babel import Babel, write_babel
HERE = os.path.dirname(os.path.abspath(__file__))
W = os.path.join(HERE, '..', '..', 'work', 'ptbr')
GAME = os.path.join(HERE, '..', '..', 'game', 'data', 'language', 'ru-ru', 'text', 'book.babel')
BACKUP = os.path.join(W, 'orig_ru-ru_book.babel')
if not os.path.exists(BACKUP):
    shutil.copy2(GAME, BACKUP)
tr = {}
for p in glob.glob(os.path.join(W, 'out', '*.jsonl')):
    for line in open(p, encoding='utf-8'):
        if line.strip():
            o = json.loads(line); tr[o['k']] = o['t']
id_map = json.load(open(os.path.join(W, 'id_map.json')))
ru = Babel(BACKUP)
new = {}
for i, (eid, _, _) in enumerate(ru.entries):
    k = id_map.get('%08X' % eid)
    if k is not None and k in tr:
        orig = ru.raw_text(i)
        nulls = len(orig) - len(orig.rstrip('\x00'))
        new[eid] = tr[k] + '\x00' * nulls
out = os.path.join(W, 'book.babel')
size = write_babel(ru, new, out)
chk = Babel(out)
assert len(chk.entries) == len(ru.entries) and chk.tail == ru.tail
print(f'translated {len(new)}/{len(ru.entries)} entries ({len(tr)} unique strings), {size} bytes -> {out}')
if '--install' in sys.argv:
    shutil.copy2(out, GAME); print('installed ->', os.path.normpath(GAME))
