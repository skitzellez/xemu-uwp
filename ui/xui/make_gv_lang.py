# xemu for Game Vault: turns gv-lang.tsv (English, pt, es, fr, de, it) into gv-lang-table.h for gv-lang.cc.
# Run from the source folder: python ui/xui/make_gv_lang.py
import io, os

here = os.path.dirname(os.path.abspath(__file__))


def c_string(s):
    out, prev_hex = '"', False
    for ch in s.encode('utf-8'):
        if ch >= 0x80:
            out += '\\x%02X' % ch
            prev_hex = True
            continue
        c = chr(ch)
        if prev_hex and c in '0123456789abcdefABCDEF':
            out += '" "'  # a hex escape would eat the next letter
        prev_hex = False
        out += {'"': '\\"', '\\': '\\\\', '\n': '\\n'}.get(c, c)
    return out + '"'


rows = []
for n, line in enumerate(io.open(os.path.join(here, 'gv-lang.tsv'), encoding='utf-8'), 1):
    line = line.rstrip('\r\n')
    if not line or line.startswith('#'):
        continue
    cols = [c.replace('\\n', '\n') for c in line.split('\t')]  # \n in the .tsv = a line break
    if len(cols) != 6 or not all(cols):
        raise SystemExit('gv-lang.tsv line %d: needs 6 filled columns, has %d' % (n, len(cols)))
    for c in cols[1:]:
        for mark in ('{}', '%d', '%s', '"'):
            if c.count(mark) != cols[0].count(mark):
                raise SystemExit('gv-lang line %d: %r count differs in %r' % (n, mark, c))
    rows.append(cols)
english = [r[0] for r in rows]
dupes = {e for e in english if english.count(e) > 1}
if dupes:
    raise SystemExit('gv-lang.tsv: English line twice: %s' % sorted(dupes))

with io.open(os.path.join(here, 'gv-lang-table.h'), 'w', encoding='utf-8', newline='\n') as f:
    f.write('/* made by make_gv_lang.py from gv-lang.tsv: edit the .tsv, not this file */\n')
    for r in rows:
        f.write('{{%s}},\n' % ', '.join(c_string(c) for c in r))
print('gv-lang-table.h: %d lines' % len(rows))
