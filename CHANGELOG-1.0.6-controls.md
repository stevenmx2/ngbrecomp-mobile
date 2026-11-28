# 1.0.6-controls — correções sobre a 1.0.5-controls

Arquivos alterados: `src/touch_pad.c`, `src/pc_menu.c`, `packaging/android/AndroidManifest.xml` (versionCode 1006).

## 1. Só o botão X animava nos menus (bug)
`sprite()` guardava no cache o **ponteiro** do nome recebido. O MENU monta `"<peça>_lit"` num buffer local (`char lit[48]`),
então toda busca seguinte comparava o buffer com ele mesmo, "achava" a primeira peça acesa carregada e devolvia aquela imagem
para qualquer botão. Agora o cache guarda uma **cópia** do nome. (Reproduzido no banco de teste: A==X==B antes, distintos depois.)

## 2. Queda de desempenho com os controles na tela
O presenter tem 2 buffers (FRAMES_IN_FLIGHT=2) e entrega um por quadro; o "redesenho incremental" exigia o mesmo buffer do
quadro anterior, então nunca valia, e **cada mudança** (stick mexendo, botão apertando) refazia a imagem inteira no
tamanho da janela (≈10 MB a 2400x1080) com filtro trilinear em float, e enviava tudo à GPU.
- A imagem agora é composta num buffer próprio; cada buffer do presenter é atualizado só com as caixas que perdeu.
- `nv2a_overlay_changed()` agora informa ao presenter só as caixas alteradas (ele já suportava; só faltava implementar).
- Cada peça é filtrada **uma vez por tamanho** (cache de bitmaps prontos, limite de 64 MB); desenhar passou a ser uma mistura inteira.
- Controles sobrepostos e acesos são redesenhados juntos, para a arte de um não apagar a do outro.
Medido no PC (1200x540, arte sintética, stick + botões mexendo, 2 buffers alternando): 6,16 ms → 0,24 ms por quadro
e 0,65 → 0,05 Mpx enviados por quadro; resultado idêntico, pixel a pixel, a um redesenho completo (0 diferenças em 600 quadros).

## 3. Controles de MENU aparecendo/alternando nas cinemáticas
`ngb_touch_menu_auto()` usava sinais que oscilam fora dos menus: quadro com poucos draws 3D (`s_screen_2d`), filme e
"event runner esperando". Agora o perfil MENU só vale para: boot antes do título, menu rodando (`s_menu_now/s_menu_last`) e
a página de controles das opções. Cinemáticas, filmes, telas de capítulo e transições de fase mantêm o perfil GAMEPLAY.
Além disso, `touch_pad.c` só troca de perfil depois que o pedido dura 60 ms (entrar no MENU) / 250 ms (sair), e a troca
não pisca mais (cada troca limpa os dedos segurados).

## 4. Animação leve ao trocar de controles
Ao mudar MENU <-> GAMEPLAY o perfil novo entra com um fade de 180 ms (só opacidade, sem misturar as duas artes).
`NGB_TOUCH_ANIMATIONS=0` desliga.

## 5. Cinemáticas e filmes: só o Start aparece
Durante filme ou evento do jogo (`ngb_movie_active()` ou estado 2 do event runner, o mesmo de `cutscene_skip.c`) os controles
somem, menos o **Start** (para pular), e os toques nos outros são ignorados. Nunca vale enquanto um menu está aberto; entra
após 120 ms e sai após 250 ms de sinal estável. O layout salvo/editor não é alterado. Sinal: `ngb_touch_cutscene_auto()` em `pc_menu.c`.

## Não alterado / a verificar no aparelho
- A cadeia de build não foi executada: o ambiente onde isto foi feito não alcança o NDK. A compilação foi checada só no PC
  (gcc, com stub do SDL) e a lógica de desenho foi testada com um banco de teste (`test/`).
- Se alguma tela 2D do jogo (título, seleção de capítulo) ainda precisar do layout MENU, é só acrescentar o sinal em
  `ngb_touch_menu_auto()`; o debounce cobre a oscilação.
