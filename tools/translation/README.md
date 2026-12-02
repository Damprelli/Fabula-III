# book.babel tools (pt-BR translation)

These tools read and write Fable III's text file,
`game/data/language/<lang>/text/book.babel`.

| Script | Purpose |
|--------|---------|
| `babel.py` | Reader and writer library. `Babel(path).texts()` returns a dict of string id to text; `write_babel(babel, {id: text}, out)` rebuilds the file. |
| `ptbr_extract.py` | Writes `work/ptbr/in/NNN.jsonl` with 500 unique strings per file. It uses the `ru-ru` string IDs and the English text where it exists, because the Russian file leaves most dialogue in English. |
| `ptbr_check.py [NNN ...]` | Checks that every `work/ptbr/out/NNN.jsonl` covers its input and keeps placeholders, image tags and line breaks. |
| `ptbr_build.py [--install]` | Builds `work/ptbr/book.babel` from the translations. With `--install`, it backs up the original to `work/ptbr/orig_ru-ru_book.babel` and copies the new file over `game/.../ru-ru/text/book.babel`. |

`GUIA.md` is the translation guide, in Portuguese. It covers the rules for
placeholders and tags, the glossary and tone.

Translations are kept as `{"k": n, "t": "..."}` lines, keyed to the extracted
strings, so the original game text never has to be redistributed. To play in
pt-BR, set the console or game language to Russian.
