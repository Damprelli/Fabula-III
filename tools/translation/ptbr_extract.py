"""Extract translatable strings for pt-BR: ru-ru IDs, English source where available."""
import json, re, os
from babel import Babel
HERE = os.path.dirname(os.path.abspath(__file__))
L = os.path.join(HERE, '..', '..', 'game', 'data', 'language') + os.sep
W = os.path.join(HERE, '..', '..', 'work', 'ptbr') + os.sep
ru = Babel(L+'ru-ru/text/book.babel'); en = Babel(L+'en-uk/text/book.babel')
te = en.texts()
order = sorted(range(len(ru.entries)), key=lambda i: (ru.tag_index[ru.entries[i][1]], ru.entries[i][2]))
uniq = {}  # source text -> key
src_of = {}  # id -> key
items = []
for i in order:
    eid = ru.entries[i][0]
    s = te.get(eid, ru.raw_text(i)).rstrip('\x00')
    if not re.search(r'[A-Za-zА-Яа-яЁё]', s) or re.fullmatch(r'[A-Z0-9_\.\-]+', s):
        continue
    if s not in uniq:
        uniq[s] = len(items); items.append(s)
    src_of[eid] = uniq[s]
os.makedirs(W+'in', exist_ok=True); os.makedirs(W+'out', exist_ok=True)
json.dump({'%08X' % k: v for k, v in src_of.items()}, open(W+'id_map.json', 'w'))
CH = 500
for c in range(0, len(items), CH):
    with open(W+'in/%03d.jsonl' % (c//CH), 'w', encoding='utf-8') as f:
        for k in range(c, min(c+CH, len(items))):
            f.write(json.dumps({'k': k, 's': items[k]}, ensure_ascii=False) + '\n')
print('items', len(items), 'chars', sum(map(len, items)), 'files', (len(items)+CH-1)//CH)
