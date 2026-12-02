# Guia de tradução pt-BR — Fable III (Xbox 360)

Entrada: `work/ptbr/in/NNN.jsonl`, uma linha por string: {"k": <int>, "s": "<texto original>"}.
Saída: `work/ptbr/out/NNN.jsonl` (mesmo NNN), uma linha por string, MESMA ORDEM e MESMOS k:
{"k": <int>, "t": "<tradução pt-BR>"}
JSON válido, UTF-8, ensure_ascii=false. Cada arquivo de saída deve ter exatamente as mesmas k da entrada.
O texto de origem é quase sempre inglês; algumas strings estão em russo — traduza do russo nesses casos.

## Regras obrigatórias
- Preserve EXATAMENTE, sem traduzir nem alterar: placeholders `%1`, `%2`, `%amount%`, `%buildingname%` (qualquer `%...%` ou `%N`),
  tags `<a_img>`, `<b_img>`, `<x_img>`, `<y_img>`, `<dpad.img>`, `<guild_seal.img>`, `<lefttrigger.img>`, qualquer `<algo.img>`/`<algo_img>`,
  tags de formatação `<s4>`, `</s4>`, `<b>`, `</b>` etc., quebras de linha `\n`, espaços duros, espaços no início/fim.
- Tags de som/emoção entre `<...>` que são palavras (ex.: `<laughs>`, `<sighs>`, `<screams>`, `<whimpers>`): traduza a palavra (`<risos>`, `<suspira>`).
  Rubricas entre colchetes `[laughs]`, `[Kiss]`, `[Hero backs off]`: traduza (`[risos]`, `[Beijo]`, `[Herói recua]`).
- Strings que parecem nomes internos/técnicos (ex.: `FableIII - retailer7 offer`, `TEXT_...`, nomes de arquivo, chaves com underscores
  ou camelCase, URLs): copie sem traduzir.
- Nomes próprios NÃO se traduzem: Albion, Bowerstone, Brightwall, Mistpeak, Millfields, Mourningwood, Silverpine, Driftwood, Aurora,
  Shifting Sands, Reaver, Logan, Walter, Elliot, Page, Jasper, Sabine, Ben Finn, Kalin, Hobson, Swift, Barry Hatch, Teresa (Theresa), Hammer, Garth etc.
  (Exceção: nomes descritivos de lugares podem ser mantidos em inglês também — prefira manter.)
- UI (menus, botões, rótulos curtos): seja conciso; tamanho próximo ao original. Ex.: Accept→Aceitar, Back→Voltar, Cancel→Cancelar,
  Continue→Continuar, Select→Selecionar, Stats→Estatísticas, Empty Slot→Espaço Vazio, Combat→Combate, Save→Salvar, Load→Carregar.
- Diálogos: português brasileiro natural e fluido, mantendo o humor britânico, ironia, gírias e o tom de cada personagem
  (camponeses informais, nobres empolados, Reaver arrogante e floreado, Jasper mordomo formal e sarcástico). Use "você" (e "vocês"),
  não "tu"/"vós". Palavrões e insultos: equivalentes brasileiros de intensidade parecida.
- Não acrescente nem remova frases. Não adicione comentários/explicações.

## Glossário
Hero→Herói (Heroine→Heroína) · Guild→Guilda · Guild Seal→Selo da Guilda · Road to Rule→Estrada para o Trono · Sanctuary→Santuário ·
Rebellion/Revolution→Rebelião/Revolução · Leader→Líder · King/Queen→Rei/Rainha · Prince/Princess→Príncipe/Princesa ·
Follower→Seguidor · Renown→Renome · Gold→Ouro · Quest→Missão · Job→Trabalho · Expression→Expressão · Gift→Presente ·
Dog→Cachorro · Balverine→Balverine · Hollow Men→Homens Ocos · Hobbes→Hobbes · Sand Furies→Fúrias de Areia ·
Crawler→Rastejante · Mercenary→Mercenário · Spire→Torre · Will (magia)→Vontade · Spell→Feitiço · Gauntlet→Manopla ·
Weapon→Arma · Sword→Espada · Hammer→Martelo · Pistol→Pistola · Rifle→Rifle · Morph→Transformação · Potion→Poção ·
Gnome→Gnomo · Chicken→Galinha · Sex→Sexo · Protected/Unprotected Sex→Sexo Protegido/Desprotegido · Shop→Loja ·
Pie→Torta · Cave→Caverna · Chest→Baú · Silver Key→Chave de Prata · Demon Door→Porta Demônio · Achievement→Conquista ·
Save game→Jogo salvo · Xbox LIVE, Xbox 360 Controller→mantenha "Xbox LIVE", "Controle Xbox 360".
