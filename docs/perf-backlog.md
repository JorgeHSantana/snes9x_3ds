# Backlog de performance: estratégia por item

> **Estado em 2026-11-05 (noite):** feitos A1, A2, B2, B3, B4, C3, D1 e a
> parte barata de C2 (move do vetor de itens); B1 tem a medição no lugar
> (`flush=`/`gpuwait=` na linha de perf), falta o flush parcial depois do
> número do console. Ficam A3 (só medir), B1, B5 (não vale o risco de
> trava), C1 (a tela inferior é double-buffered: redraw parcial precisa de
> dois frames ou flicker) e o resto de C2 (reconstrução das abas). O texto
> abaixo é o plano original, mantido como registro do raciocínio.

> **2026-11-13:** a seção E levanta as oportunidades do core para o Old
> 3DS (nada medido ainda; começa pelo E0).

Levantamento de 2026-11-05 (quatro auditorias de leitura: menu, core,
renderização, plataforma). O que já entrou está no CHANGELOG (Unreleased) e
no journal do mesmo dia. Este documento cobre o que FALTA, com a estratégia
de correção, como validar e o que pode dar errado. Ordem: por ganho esperado
dentro de cada grupo. Os números de ganho são estimativas de leitura de
código, não medições; a linha `[perf][frame]` do console (campo
`core=`/`ppu=`/`draw=`) é a régua final para todos.

Regra geral: um item por commit, medido antes e depois com a mesma ROM e o
mesmo savestate, e as cenas douradas do Azahar (`tools/azahar-validate`)
rodadas sempre que a mudança toca a renderização.

---

## A. Core da emulação (63-77% do frame)

### A1. CPU_SHUTDOWN por jogo: pular os loops de espera por NMI

**Situação.** `CPU_SHUTDOWN` não é definido em lugar nenhum. Os restos do
mecanismo do Snes9x 1.43 estão em `getset.h` (WaitAddress), `ppu.cpp`
(leitura de `$4212` grava `WaitAddress`), `cpuexec.cpp:364` e nos 23
`#ifdef` de `cpuexec-ops.h`; `BranchCheck0/1()` são macros vazias. Os
speedhacks `Op42` (`cpuexec-ops.h:7222`, `memmap.cpp:3888-4030`) cobrem
cerca de 22 títulos patcheados à mão, e MMX3 não está entre eles. Todo jogo
que espera o vblank num `LDA $4210 / BPL` executa esse loop instrução por
instrução.

**Estratégia.**
1. Reativar a detecção na ramificação, não no `#ifdef` antigo: nos opcodes
   de branch tomado, comparar `CPU_PC` com `CPU.WaitAddress`; se igual e
   `CPU.WaitCounter` passou de 1, avançar `CPU_Cycles` para `CPU.NextEvent`
   (exatamente o que `Op42` já faz em `cpuexec-ops.h:7283-7290`).
2. `WaitAddress` é gravado pelas leituras de `$4210`, `$4212`, `$2140-$2143`
   e dos contadores H/V, e limpado por qualquer escrita de memória
   (`CpuSetByte`). Sem a limpeza na escrita, um loop que altera RAM vira
   falso positivo.
3. Toggle por jogo no `.cfg` (`IDLELOOP=0/1`), default OFF na primeira
   versão; picker "Idle Loop Skip" na aba Emulator. Default ON só depois de
   uma rodada de campo.
4. Não tocar o caminho SA-1 (`S9xMainLoopWithSA1`) nesta etapa.

**Validação.** Azahar: todas as cenas douradas (bit a bit); as cenas de MSU-1
(o handshake de áudio é o primeiro a quebrar). Console: `core=` da linha de
perf em MMX3, Chrono Trigger (IRQ pesado), Super Mario World, e um jogo com
APU em lockstep (Earthworm Jim). Teste de host: um loop sintético que lê
`$4212` e ramifica, confirmando que `CPU_Cycles` salta para `NextEvent` e
que uma escrita de RAM dentro do loop desarma o salto.

**Ganho / risco.** 10-30% do core em jogos que esperam o NMI; zero em jogos
que ocupam o frame inteiro. Risco médio: efeitos sincronizados por IRQ e o
handshake com a APU podem desincronizar, por isso é por jogo e começa OFF.
Esforço médio (branches + hooks de leitura + limpeza na escrita + menu).

### A2. SPC700 idle: dormir enquanto o driver faz poll do timer

**Situação.** `APUShutdown()` é macro vazia (`spc700.cpp:70`),
`apu_get_reg` não grava `WaitAddress` (`apumem.h:26-48`) e
`S9xUpdateAPUTimer` roda o SPC até `CPU.Cycles` sempre (`apu.cpp:943-1001`).
Cerca de 6 mil opcodes de SPC por frame, boa parte lendo `$FD`/`$F4` em
loop.

**Estratégia.**
1. Dois endereços de espera (como no 1.43): a leitura de `$F4-$F7` e de
   `$FD-$FF` grava `IAPU.WaitAddress1/2 = IAPU.PC`; a escrita em RAM da APU
   limpa os dois.
2. No dispatch (`apu.cpp:961`), se `IAPU.PC` bate com um dos dois e nenhum
   tick de timer está pendente, avançar `APU.Cycles` para
   `nextEventCycles` em vez de executar.
3. Manter os casos especiais já existentes (Terranigma, Clock Tower em
   `apu.cpp:812-840`), que leem de volta a porta.
4. Mesmo toggle por jogo de A1 (`IDLELOOP` cobre CPU e APU), ou um segundo
   bit se um jogo precisar de só um dos dois.

**Validação.** Como A1, com ênfase nas cenas de MSU-1 e em jogos com música
de streaming pela APU (Tales of Phantasia, Star Ocean). Áudio comparado por
captura do Azahar (o harness já grava WAV nos probes de MSU-1).

**Ganho / risco.** 2-5% do frame. Risco médio (o 1.43 tinha relatos de
dessincronia de áudio). Esforço médio.

### A3. Experimento -O2 vs -O3 nos arquivos do core

**Decidido (2026-11-10):** o Jorge rodou as builds -O2 no console e ficaram
melhores; `-O2` virou o padrão do Makefile (tudo, não só o core). Ele não
disse qual das duas variantes nem mandou números: falta um log com `core=`
para registrar o ganho. Próxima comparação: `make 3dsx CORE_OPT=-Os`
(`output/snes9x_3ds_Oscore.3dsx`). Azahar SBS em três cenas: bit-idêntico
à base em -O3.

**`-Os` no core (2026-11-12): quebra.** O GCC 16.1 em `-Os` perde a escrita no
registrador global do PC (r9, `fastCPUPC`) nos opcodes de desvio de
cpuexec.cpp; o console dá data abort no primeiro desvio tomado (dump em
#80, log de sessão por console). Não medido. Para tentar de novo: `-Os` em
tudo do core menos cpuexec.cpp, ou PC fora do registrador global.

**Builds prontas (2026-11-07):** `make 3dsx OPT_FLAGS="-g -O2"` (tudo em
-O2) e `make 3dsx CORE_OPT=-O2` (só `source/Snes9x`). Comparar `core=` e
`ppu=` da linha `[perf][frame]` no console, mesma ROM e savestate.

**Situação.** O ARM11 tem 16 KB de I-cache e, no Old mode, sem L2. `-O3`
desenrola e inlina agressivamente `cpuexec`/`ppu`/`gfxhw`.

**Estratégia.** Nada de decidir por teoria: um alvo `make release
RELEASE_OPT_FLAGS="-O2"` e uma variante com `-O2` só em `source/Snes9x/*.cpp`
(regra por diretório no Makefile). Três builds, mesma ROM e savestate,
`[perf][frame]` por 300 frames cada, comparar `core=` e `ppu=`. Fica o que
medir menor. Sem mudança funcional.

**Ganho / risco.** Desconhecido (pode ser negativo). Esforço pequeno para
medir, pequeno para manter.

---

## B. Renderização (ppu ≈ 1,5 ms + draw ≈ 1,0 ms por frame)

### B1. Flush parcial do linear heap no fim do frame

**Feito (2026-11-07).** `gpu3dsFrameEnd` passa `GX_CMDLIST_FLUSH` e flusha
só o que o frame escreveu: cada `SVertexList` (`from + count` vértices da
metade atual, também antes de trocar de metade), o IBO das camadas
(`iboUsed`), o scratch das sombras no ponto de escrita, o ring do glow e
as linhas tocadas dos dois caches de tile (`tileCacheDirtyLo/Hi`,
`mode7CacheDirty`). `-DGPU_FULL_FLUSH` volta ao flush total. Medido no
console pelo `flush=` da linha de perf: antes 264-275 µs (New), 1144 µs
(Old).

**Seguimento (2026-11-12).** No modo Old o parcial ficou em 740 µs: o
custo é por chamada (uns 40 µs), não por byte. `flush_span.h` e as marcas
de escrita em `gpu3dsFlushFrameWrites` descarregam cada buffer uma vez, só
o que um desenho lê, e nada num frame sem desenho: de 21 chamadas por
frame desenhado para 7 a 13 (`fcalls=` na linha de perf).

**Situação.** `gpu3dsFrameEnd()` chama `C3D_FrameEnd(0)`
(`3dsimpl.cpp:1164`, default em `3dsgpu.h:669`). Com flags 0 o citro3d faz
`GSPGPU_FlushDataCache` do linear heap INTEIRO
(`libs/citro3d/source/renderqueue.c:212-217`): atlas de tiles de 2 MB, todos
os VBOs duplos, buffers de áudio e de MSU-1, tudo, escrito ou não.

**Estratégia.**
1. Medir primeiro: habilitar `TIMER_FLUSH` e `TIMER_GPU_WAIT`
   (`3dstimer.h`, hoje `PROFILING_DISABLED`) num build de console e ler os
   dois por 300 frames. Se o flush medir abaixo de 0,2 ms, parar aqui.
2. Passar `GX_CMDLIST_FLUSH` e flushar só o que o frame escreveu: a metade
   ativa de cada VBO de cena (`list->data`, `count × vertexSize`), o scratch
   de índices, o ring do glow, e as linhas do atlas tocadas (acompanhar
   min/max de `texturePosition` em `cache3dsCacheSnesTileToTexturePosition`,
   `3dsimpl_tilecache.cpp:30-38`).
3. Manter um `#define` que volta ao flush total, para diagnosticar.

**Validação.** Azahar não reproduz cache de CPU (sempre coerente), então a
prova é no console: tile fantasma ou lixo em tiles novos indica buffer
esquecido. Rodar MMX3, um jogo de Mode 7 (F-Zero) e um com muita troca de
VRAM (Yoshi's Island).

**Ganho / risco.** 0,2-1 ms por frame (o número real sai do TIMER_FLUSH).
Risco médio: um buffer esquecido rende tiles errados, visível mas não
fatal. Esforço pequeno.

### B2. allowDefer para escritas de OAM

**Situação.** Só `$2122` (CGRAM) marca `allowDefer`
(`ppu.h:822-824`, `gfxhw.cpp:4046-4049`); qualquer byte de OAM força
`FLUSH_REDRAW` de TODAS as camadas da seção. No Super Mario Kart são 8
seções por frame, 3 delas por OAM; uma seção de 3 linhas custa ~190 µs
porque a varredura de tiles de BG (33 × 4 BGs) é paga por linha de tiles
tocada, não por scanline.

**Estratégia.**
1. Nas escritas de `$2104` e `$2101`, setar `allowDefer` e marcar que só a
   camada OBJ mudou (`shouldRenderThisSegment` já tem o gate por camada em
   `gfxhw.cpp:4051-4066`).
2. O flush seguinte não-diferível força todas as camadas, como já acontece
   com a paleta: o caminho de catch-up existe, é só reutilizar.
3. Contar seções por frame no log de perf (`sections=`) antes e depois.

**Validação.** Azahar: cenas `layer-toggle`, `alttp-transition` e as de
MMX3, bit a bit contra as douradas; adicionar uma cena de SMK (OAM por
scanline) com fbdump.

**Ganho / risco.** 0,3-0,5 ms em jogos com muitas seções por OAM, zero nos
outros. Risco médio: sprite de uma seção aparecendo com a BG da seção
anterior se o catch-up falhar. Esforço pequeno-médio.

### B3. Lookup de tile empacotado

**Situação.** Cada tile faz três leituras aleatórias dependentes:
`vramCacheHashToTexturePosition[hash]` (256 KB),
`GFX.VRAMPaletteFrame[8192][16]` (512 KB, `gfx.h:89`) e `BG.Buffered[]`,
mais `paletteFrame[pal]`. Cerca de 2.900 tiles por frame por olho, logo
6-9 mil misses prováveis de cache, disputando a L2 com o core.

**Estratégia.**
1. Uma entrada de 32 bits por (tile, paleta): `{texturePos:14,
   paletteStamp:16, blank:1}`, uma única linha de cache por lookup.
2. `VRAMPaletteFrame` vira `u16` (os contadores só precisam diferir; o reset
   em `ppu.cpp:2697` já zera, tratar o wrap).
3. Manter o pareamento de frame alternado (`p^1`) e o pool da variante
   HDMA, que dependem desses campos.

**Validação.** Azahar: todas as douradas (qualquer erro aqui é visual e
imediato). Console: `ppu=` antes e depois.

**Ganho / risco.** 0,2-0,4 ms no `ppu=`. Risco baixo-médio. Esforço médio.

### B4. Sprites em seções pequenas emitidos por tile

**Situação.** `S9xDrawOBJSHardware` só usa o caminho de sprite inteiro
quando `EndY - startY >= 16` (`gfxhw.cpp:2846`); abaixo disso cada coluna
de sprite vira um quad 8×1 por linha (`gfxhw.cpp:2976-2983`), 8× os
vértices e 8× os lookups de B3.

**Estratégia.** Depende de B2: com as seções por OAM eliminadas, as seções
pequenas quase somem. O que sobrar: baixar o limiar de 16 linhas (o caminho
rápido limpa uma lista de 128 entradas, barato) ou percorrer runs de sprite
por linha de tile. Manter o caminho por linha para rotação de
FirstSprite+Y.

**Validação.** Cenas de MMX3 e SMK no Azahar. **Ganho:** 0,1-0,3 ms em
jogos com muitas seções. Risco baixo, esforço pequeno.

### B5. Índice sequencial estático

**Situação.** Quando uma camada tem mais de uma seção por alvo
(`useDrawArraysForTiledLayers = false`, `3dsimpl_gpu.cpp:1620`),
`gpu3dsDrawTiledLayer` grava um índice `u16` sequencial para cada vértice
(`:321-332`) e a passada de sombra repete (`:778-781`).

**Estratégia.** Um IBO identidade alocado uma vez e um ponteiro-base por
batch. Respeitar a regra tudo-ou-nada DrawArrays/DrawElements
(`developer-gotchas.md`: misturar trava o hardware).

**Validação.** Console obrigatório (a trava não reproduz no Azahar).
**Ganho:** 20-40 µs e menos bytes para B1 flushar. Risco baixo se a regra
for respeitada, esforço pequeno.

---

### B6. Quads pela CPU, sem geometry shader

**Estado: descartado (medido em 2026-11-10).** Passos 10 e 11 do GPU
Cost Probe no console: o geometry shader mais o setup custam 0,16 us por
quad; o vertex shader custa 0,3 us por vértice. Emitir quatro vértices
pela CPU tira o primeiro e paga dois vertex shaders a mais: 0,45 us por
quad mais caro. Não fazer. O vertex shader é o maior pedaço do custo por
tile: o que rende é cortar vértices (fantasmas do blur) ou encurtar o
vertex shader.

---

### B7. Imagem pronta da camada (layer scratch image)

**Estado: ligado por padrão (medido no console em 2026-11-10).** Um BG
desenhado muitas vezes no frame (main e sub, dois olhos, fantasmas do
blur) é desenhado uma vez numa imagem 512x256 e cada passada vira um
quad por plano de prioridade, com o mesmo shader, então shift, tinta,
alpha do fantasma, depth, stencil e alpha test valem igual. Lógica pura
em `source/layer_scratch.h` (varredura, modelo de custo com margem de
20%, tier), uso em `3dsimpl_gpu.cpp` (`layerScratchDecideAndBuild`,
`layerScratchDraw`).

- Sem VRAM (186 KB livres): as oito imagens são fatias de 256 KB da
  textura do Mode 7 (`SNES_SCRATCH`, alias de 512x256 RGBA5551). Fora de
  telas Mode 7, com um segundo de espera na saída; a volta ao Mode 7
  redesenha as quatro seções.
- Entra só quando paga: `passes * (verts * 380 + tilePx * 9)` contra a
  montagem mais `passes * bbox * 9` ns. Dois planos intercalados em tela
  cheia não pagam (duas caixas cheias de fill); camada com coverer do
  occlusion cull fica de fora; shift fracionário (modo Continuous) cai
  nos tiles.
- Depois das montagens o frame é flushado e dividido (`gpu3dsFrameSplit`):
  no console a unidade de textura lê o conteúdo velho de um alvo
  renderizado na mesma lista de comandos.

**Validação.** Azahar bit-idêntico com `-DLAYER_SCRATCH_FORCE` (todo
candidato pela imagem) em mmx3zp-dam-light, mmx3-sbs-fx1-full,
mmx3-pillar-blur6, smk-boot e shadow-smw-on, e sem o force na represa
(BG2, 1914 vértices, 8 passadas, um plano). 
**Medido** (New 3DS, MMX3 ZP fase pesada, perfil do Jorge, a cena
anda): 21.628 vértices por frame para 8.528; carga do frame 15.432 us
para 13.139 us; frames acima do orçamento 137 para 48; desenhos pulados
68 de 240 para 26. Ganho de 2,3 ms, menos que os 5 ms estimados: o quad
de cada passada preenche a caixa inteira da camada. `gpu=` não serve
para comparar (14.884 contra 15.096 us): com a imagem a lista é
submetida no começo do frame e a contagem inclui espera pela CPU.
Imagem limpa no console. O passo 12 do probe agora DESLIGA a imagem;
`-DLAYER_SCRATCH_OFF` compila sem ela.

---

### B8. Walk de BG por linha de tiles

**Estado: feito (2026-12-26) em dois passos; o primeiro não rendeu no
console, o segundo rendeu: `ppu=` de 3,68 para 2,35 ms em modo Old.** O
walk de um BG
(`S9xDrawBackgroundHardwarePriority0Inline`, modos 0, 1 e 3) expandia
`S9xDrawBGFullTileHardwareInline` dentro da função da camada inteira:
cerca de 140 instruções por tile, a maior parte lendo e gravando na
memória o cursor da lista de vértices, três contadores e a linha do
layer-use, com os registradores disputados pelos caminhos raros
(primeiro decode, posição nova no atlas, paleta mudada, variantes de
paleta do HDMA, fatias do preenchimento de prioridade).

Agora uma linha de tiles é uma função própria (`S9xBgWalkRow`, uma por
tamanho de tile e profundidade de cor): o tile já decodificado com a
paleta atual vai direto para os dois vértices, gravados como cinco
palavras de 32 bits; o resto sai por `S9xBgWalkConvert` e
`S9xBgWalkTexture`, que rodam o código genérico. Contadores num
registrador só, escritos uma vez por walk (`layerUseMarkN`).

- Fica no caminho antigo: mosaico, offset-per-tile (modos 2, 4, 6) e
  hi-res (5, 6).
- BG com as duas prioridades em profundidades diferentes
  (`fillWidth != 0`, preenchimento de vãos do #70): terceira cópia do
  corpo da linha, que guarda a corrida de tiles da outra prioridade; a
  fatia em si é rara e sai por `S9xBgWalkSlice`. As larguras vêm de
  `source/3dsbgfill.h` (testado no host).
- `-DBG_WALK_GENERIC` compila o walk antigo; `-DPROBE_PPU_WALK` loga o
  tempo por camada e um hash do que cada walk deixa (vértices,
  contadores, linhas do layer-use). Dois builds que andam os mesmos
  quadros logam o mesmo hash.

**Medido (Azahar, represa do MMX3 ZP, parada):** walk de BG1/BG2/BG3 de
338/570/543 us para 158/289/269; `ppu=` 1461 para 820 us; core 3325
para 2684 us.

**No console (1eeecc1, modo Old, 268 MHz + L2 e 804 MHz sem L2): nada.**
`sub=` 2,25 a 2,60 ms contra 2,40 a 2,66 de antes, nos três modos. A
primeira versão só usava o walk novo com `fillWidth == 0`, e o perfil 3D
do Jorge para esse jogo tem prioridades do mesmo BG em profundidades
diferentes (inferido: o tempo não mudou em modo nenhum, nem no que tem
L2, e a conta de frequência dá 89% do `sub=` proporcional ao relógio;
não vi o arquivo). As cenas do Azahar não tinham `BGnP1`. Com o segundo
passo o walk novo roda também nesse caso: cena `mmx3zp-dam-fill`, `ppu=`
de 1825 (walk antigo) para 977 us; sem preenchimento continua 818. A
linha `[perf][walk]` do log diz quantos tiles foram por linha, quantos
com preenchimento ligado e quantas fatias saíram.

**No console (9c27fed, mesma sessão, represa na água, quadro desenhado,
mediana, us sem descontar a medição):** a linha `[perf][walk]` deu
`by row=2850 (gap fill=2850 slices=0)`: a inferência estava certa.

| modo | ppu 1eeecc1 | ppu 9c27fed | draws pulados de 300 |
|---|---|---|---|
| Old (268 MHz, sem L2) | 3681 | 2352 | 75 para 60 |
| 268 MHz + L2 | 3394 | 1840 | 59 para 18 |
| 804 MHz sem L2 | 1685 | 1399 | 11 para 3 |
| New (804 MHz + L2) | 1045 (6d49c8b, descontada) | cerca de 590 | 0 |

Com L2 o ganho é o do Azahar (46%); sem L2 a 268 MHz, 36%; a 804 MHz
sem L2, 17%: ali o walk já é limitado por memória. Em modo Old o core
médio do quadro foi de 10,96 para 10,42 ms e a carga de 96 para 95%:
ainda pula um quinto dos draws.

**Validação.** Hash idêntico ao do walk antigo em todas as janelas de
17 cenas (as 11 de MMX3/ZP, ALttP, DBZ, SMW, Yoshi e SMK, mais boots
de MMX, F-Zero, DBZ, ALttP, Star Fox e Super Road Blaster, este com
160 decodes por quadro, e SMW em 512 de largura). **Não exercitado por
cena nenhuma:** tiles 16x16, BG de 256 cores, direct colour e variantes
de paleta do HDMA; esses caminhos reusam o código genérico na parte da
textura, mas a montagem do tile 16x16 foi copiada e não rodou.
Preenchimento de vãos: hash idêntico com perfis `BGnP1` nos dois
sentidos (prioridade 1 à frente e atrás) em ALttP (46 e 47 fatias por
quadro, larguras de 3 a 14 px), MMX3 (29), Mega Man X, e sem fatia na
represa, SMW, Yoshi, DBZ e SMK. O A/B pegou um contador errado na
primeira versão (`bgWalkSliced` só conta fatia mais estreita que 8 px).

**O que sobra no `ppu=`:** cerca de 60 instruções por tile. O passo
seguinte seria não refazer o walk quando o BG não mudou (lista de
vértices guardada entre quadros, deslocada pelo scroll); a invalidação
por paleta, tilemap e tile é o risco.

---

## C. Menu (restos depois do lote de 2026-11-05)

### C1. Tela inferior repintada inteira por movimento de cursor

**Situação.** `menu3dsDrawEverything` (`3dsmenu.cpp:491-644`) faz três
preenchimentos de largura total, 14 linhas de texto com blend por pixel
(`3dsui.cpp:295-325` lê o framebuffer por glyph), abas, barra, bateria e
versão, a cada redraw; o tema RetroArch soma um xadrez de tela cheia.

**Estratégia.** Redesenhar só as duas linhas cuja seleção mudou (a anterior
e a nova), mantendo o fundo; redraw completo só em troca de aba, scroll e
diálogo. Precisa de um "dirty rows" no `SMenuTab`.

**Validação.** `menu_help.py` (probe de menu com o Mac destravado) para as
16 capturas; olho no console para rastro de cursor.

**Ganho / risco.** 1-3 ms por frame de menu. Risco médio de sujeira visual
(linha não limpa). Esforço médio. Só vale se o menu continuar lento depois
do lote atual.

### C2. Abas 3D/Effects reconstruídas a cada toggle

**Situação.** `showMenu` chama `stereo3dMarkTabsDirty()` sempre
(`3dsmain.cpp:4079`) e cada checkbox/radio/picker dessas abas devolve -1
(`3dsmenu.cpp:1108-1131`), reconstruindo `makeStereo3dMenu` +
`makeEffectsMenu`: três `std::string`, um `std::function` e um vetor de
picker por item, copiados por valor em `menu3dsAddTab`.

**Estratégia.** Reconstruir só quando o CONJUNTO de linhas muda (Hide
Unused, lista de perfis, Off escondendo um bloco); caso contrário apenas
atualizar `Value` dos itens; `std::move` dos vetores em `menu3dsAddTab`.

**Validação.** `menu_help.py`. **Ganho:** some o engasgo por toggle. Risco
baixo, esforço pequeno-médio.

### C3. Animações fixas

**Situação.** Troca de aba = 6 redraws + 6 vblanks (100 ms mínimo); abrir e
fechar diálogo = 16 frames cada com blend de tela cheia (270 ms).

**Estratégia.** `ANIMATE_DIALOG_STEPS` 8 → 4 e pular o redraw do fundo nos
frames em que nada se moveu. Gosto pessoal: decidir no console.

**Ganho:** sensação de resposta. Risco zero, esforço mínimo.

---

## D. Plataforma

### D1. Mixer em três passadas por bloco

**Situação.** `S9xMixSamplesIntoTempBuffer` → `MixBuffer` int32
(`soundux.cpp:112`), depois volume para L/R separados
(`impl3dsOutputSoundSamples`), depois o loop de intercalação em
`3dssound.cpp:131-135`. Três passadas sobre cada bloco de 256 frames.

**Estratégia.** Uma variante da rotina de volume que grava estéreo
intercalado direto em `wb->data_vaddr`, eliminando `stagingL/R`.
`ReverseStereo` já é tratado no mixer.

**Validação.** Captura WAV do Azahar comparada bit a bit com a anterior
(mesma ROM, mesmo savestate, 5 s).

**Ganho / risco.** 5-10 µs por bloco de 8 ms, mas no Old 3DS isso cai na
fatia de 30% do syscore que o FLAC divide. Risco baixo, esforço pequeno.

---

## E. Core no Old 3DS: levantamento de 2026-11-13

Leitura de código e de disassembly (build release `-O2`, GCC 16.1), sem
nenhuma mudança de código. **Nada aqui foi medido**: os ganhos são
estimativas e o E0 existe para trocá-las por número. Um item por commit,
como no resto deste documento.

### Fatos (base para todos os itens)

- Régua: Old mode, MMX3 Zero Project (MSU-1), represa, build 46a12c1:
  `core=` 12,7 ms (dos quais `ppu=` 1,9 a 2,1), carga 107%, 124 draws
  pulados de 300. Para a carga cair a 100% falta cerca de 1,2 ms.
- `core=` mede só `S9xMainLoop` (`source/3dsimpl.cpp`, `coreTick0`): 65816 +
  SPC700 + eventos de linha + DMA/HDMA + `ppu=`. O mixer do DSP roda em
  outra thread (core 1, fatia do syscore) e não entra. `S9xSyncSpeed` é
  vazio. É tempo de relógio: preempção da thread principal também conta.
- Nessa cena `idle=` é cerca de 0,5 por frame e `aidle=0`: nem o skip do
  65816 (A1) nem o do SPC700 (A2) atuam. O core roda cheio.
- Conta de padeiro: 10,6 ms fora do PPU = 2,85 M de ciclos do ARM por frame
  = cerca de 10,9 mil ciclos por linha do SNES (262 linhas). Uma linha tem
  1364 master cycles: de 50 a 75 instruções do 65816 e cerca de 20 do
  SPC700. O caminho rápido de uma instrução (`OpA5M1`, LDA dp) tem 28
  instruções ARM mais 11 do laço. Ou cada instrução ARM custa uns 3 ciclos
  (cache miss, salto indireto sem previsão), ou existe custo fixo por linha
  que ninguém mediu. A leitura não separa as duas coisas.
- Tamanho de código contra 16 KB de I-cache (4 vias, sem L2 no Old mode):
  `cpuexec.o` 212.772 B em 564 funções (handlers de 24 a 600 B),
  `S9xDoHBlankProcessing` 1.972 B, `S9xMainLoop` 1.680 B, `spc700.o`
  23.256 B, `soundux.o` 33.773 B. A cada linha o fluxo alterna três regiões
  de código: handlers do 65816, evento de linha, handlers do SPC700.
- Laço do 65816 por opcode (`EXECUTE_ONE_OPCODE` em `cpuexec.cpp`, 20
  cópias): `ldrb` do opcode, `ldr` do handler, `blx`, depois `ldr
  CPU.Flags` + `cmp` + `bne`, `ldr CPU.NextEvent` + `cmp` + salto, `ldr
  CPU.MemSpeed` + `add`. Registradores globais: r11 tabela de opcodes, r10
  ciclos, r9 PC. O r8 é salvo no prólogo e está livre.
- Laço do SPC700 por opcode (`S9xUpdateAPUTimer` em `apu.cpp`, 10 cópias):
  11 instruções com 5 loads e 1 store, todo o estado em memória
  (`APU.Cycles`, `IAPU.PC`), o byte do opcode lido duas vezes, a tabela
  `APU.S9xAPUCycles` com 4 bytes por entrada (1 KB). Os handlers ficam em
  outra unidade (`spc700.cpp`) e cada um recarrega os ponteiros de literal.
- `S9xUpdateAPUTimer` roda em todo `HBLANK_END_EVENT` (262 vezes por frame)
  e em todo acesso da CPU a $2140-$217F (`ppu.cpp`, leitura e escrita), que
  sincroniza o SPC700 até o ciclo atual antes de ler ou escrever a porta.
- Escritas do SPC700 no DSP não têm carimbo de tempo: entram numa fila
  (`S9xSetAPUDSPLater`) que o mixer esvazia a cada bloco de áudio.

### E0. Medir antes de mexer (obrigatório, primeiro)

**Estratégia.** Build de sonda (`EXTRA_DEFINES=-DPROBE_CORE`, com
`make clean` antes e depois) que acrescenta à linha `[perf][frame]`:

- `apu=` us por frame dentro de `S9xUpdateAPUTimer` (par de
  `svcGetSystemTick` dentro da função, cobre todos os chamadores);
- `hb=` us por frame em `S9xDoHBlankProcessing`, descontados `apu=` e
  `ppu=`; `dma=` us por frame em `S9xDoDMA` e `S9xDoHDMA`;
- contadores por frame: `ops=` (opcodes do 65816), `aops=` (opcodes do
  SPC700), `acalls=` (chamadas de `S9xUpdateAPUTimer`), `slow=` (acessos
  que caem em `S9xGetByteFromRegister`/`S9xSetByteToRegister`);
- `svc=` custo de um par de ticks, calibrado uma vez no boot com mil pares
  seguidos, para descontar a própria sonda (são mais de 500 pares por
  frame).

Segunda sonda, só para o Azahar (contagem é lógica, não depende de tempo):
histograma de opcodes do 65816 (por byte e por tabela M/X) e do SPC700 ao
longo de 600 frames da cena, escrito no log na saída. Cruzar com os
tamanhos de `nm -S --size-sort build/Snes9x/cpuexec.o` para saber quantos
bytes somam os handlers que cobrem 95% das execuções.

**Como ler.** `ops=` × custo plausível por opcode contra o tempo que sobra
depois de `apu=`, `hb=`, `dma=` e `ppu=` diz se o gasto é por instrução ou
por linha. O histograma diz se o conjunto quente cabe em 16 KB (se couber
folgado, o E2 vale pouco).

**Risco.** Nenhum para o produto: é build de sonda, não vai para nightly.

**Resultado (2026-11-13, Azahar, cena `mmx3zp-dam-light`, build
`-DPROBE_CORE_HIST`).** Por frame: `ops=` 13.736, `aops=` 4.441, `acalls=`
265, `hbcalls=` 525, `slowr=` 14, `sloww=` 197. O caminho lento de
registradores é desprezível nesta cena. O histograma mostrou que 61% dos
opcodes do 65816 eram dois: `LDA $09CE` (0xAD) e `BEQ` (0xF0) em 80:8103,
o laço em que o jogo espera o NMI, cerca de 4,2 mil voltas por frame. O
idle skip (A1) reconhecia o laço e não agia: 87,5% dos desvios tomados
eram barrados porque havia um IRQ pendente, e em todos esses casos o IRQ
estava mascarado pelo flag I (o jogo deixa um IRQ sem reconhecer atrás de
SEI). Corrigido em `idle_skip_interrupt_due` (source/idle_skip.h): só barra
o IRQ que a CPU iria atender. Depois: `ops=` 6.406 por frame (53% a menos),
258 pulos por frame. Tempo no console ainda não medido; a sonda de tempo
(`-DPROBE_CORE`, sem HIST) é a que vai para o console.

O SPC700 continua em laço de espera sem pulo (`aidle=` 0, cerca de 10
instruções por volta com CALL/RET: f0, e5, d0, 6f, 3f, 60, 65, 84, c4,
fd). É o próximo a investigar, antes do E1: se o A2 passar a pegar esse
laço, o E1 perde parte do motivo.

**Console (2026-11-14, nightly e580574, Old mode, represa do MMX3 ZP,
log em #80, log de sessão por console).** `core=` médio 11,5 ms em 17
janelas (10,3 a 12,9), contra 12,7 ms da base f5f2ac3 (12,3 a 13,2): cerca
de 1,2 ms a menos, 9%. Carga média perto de 100% (93 a 108), contra 106%.
`idle=` foi de cerca de 150 para cerca de 220 por frame; `skipped-draws`
não mudou (cerca de 130 de 300). O trecho jogado não é idêntico ao da
base, então o número vale como ordem de grandeza.

**O laço do SPC700 (Azahar, mesma sonda, histograma por endereço).** 93%
dos opcodes do SPC700 são 12 instruções do laço principal do driver de som
da Capcom, cerca de 345 voltas por frame:

    02f9 CALL $046a      046a MOV A,$00F4   0470 BNE $046a   048c RET
    02fc MOV A,$00FD     046d CMP A,$00F4   0472 MOV Y,A
    02ff CLRC            0300 ADC A,$B1     0473 BEQ $048c
    0302 MOV $B1,A       0304 BEQ $02f9

Lê a porta 0 (sem comando), lê o timer 0 (sem tique), soma em `$B1` e
grava o mesmo valor. O A2 não pega por dois motivos: o desvio volta para o
CALL, que não é a instrução de leitura marcada, e uma volta dura cerca de
40 ciclos do SPC contra 65 por linha, então mesmo pulando sobraria uma
volta por chamada de `S9xUpdateAPUTimer` (265 por frame). O que resolve é
dormir: provar que a volta é um ponto fixo (mesmo desvio tomado duas vezes
seguidas com os mesmos registradores, nenhuma escrita que mude RAM,
nenhuma escrita em $F0-$FF, nenhuma leitura do DSP, nenhum timer lido
diferente de zero) e não executar mais nada até um tique de timer ou uma
escrita da CPU nas portas, que já marcam `IAPU.APUExecuting = TRUE`. Vira
o item E1a, antes do E1.

**Divisão do core (2026-12-26, Azahar, cena `mmx3zp-dam-fx`, perfil
amostrado `[perf][core]` de source/core_profile.h, descontada a própria
medição).** Quadro desenhado, 3,44 ms no Azahar (contagem de instruções):
desenho de tiles 43% (tela sub 0,93 ms, principal 0,52 ms), laço de opcodes
do 65816 36%, evento de linha 10%, SPC700 6%, HDMA 3%, DMA 2%. No console
(nightly 84c202d) o desenho de tiles custa 2,5 vezes o número do Azahar e o
resto 3,4 vezes (6,5 a 6,9 ms contra 1,97); um laço apertado de dados tinha
dado 1,7 vezes. A linha `[perf][core]` vai na nightly para dizer qual parte
carrega essa diferença no console; E1 a E5 esperam esse número.

### E1a. SPC700 dorme num ponto fixo provado (feito, 2026-11-14)

Implementado em `source/apu_sleep.h` (lógica pura, `tests/test_apu_sleep.cpp`)
e ligado em `spc700.cpp`, `apumem.h`, `apu.cpp`, `ppu.cpp`, `cpuexec.cpp` e
`snapshot.cpp`. Todo desvio tomado registra a assinatura completa dos
registradores e o ciclo; toda mudança (escrita que altera um byte de RAM ou
uma porta de saída, qualquer outra escrita em registrador, leitura do DSP,
leitura de timer que devolve não zero, tique de timer, escrita da CPU em
$2140-$2143, acerto do skip antigo) marca `dirty`. Voltar à mesma assinatura
sem `dirty` prova o período. Dormindo, `S9xUpdateAPUTimer` só avança os
timers; um passo que mudaria $FD-$FF ou uma escrita da CPU numa porta acorda
antes, avançando o contador por períodos inteiros. Fora de `SAPU`/`SIAPU`:
o formato do save state não muda.

Contagens no Azahar (`-DPROBE_CORE_HIST`), opcodes do SPC700 por frame:

| cena | sem dormir | dormindo | sonos por frame |
|---|---|---|---|
| `mmx3zp-dam-light` | 4.441 | 383 | 2 |
| `mmx3-glow` (fase 1, música) | 4.330 | cerca de 2.280 | 2 |
| `alttp-transition` (N-SPC, skip antigo) | 3.343 | 3.343 | 0 |

Equivalência: a sonda grava um hash da RAM do SPC700 e das portas de saída a
cada relatório; contra a base `-DPROBE_NO_APU_SLEEP` o hash é igual em todos
os relatórios das três cenas, e os opcodes do 65816 também. Não conferido:
imagem (captura falhou, tela bloqueada), som de ouvido, tempo no console.
Por que a fase 1 só cai pela metade: com música o driver trabalha a cada
tique e o sono recomeça depois de cada um; o resto é trabalho de verdade.

Console (2026-11-14, nightly 742ed94 contra e580574, New 3DS em modo Old,
represa do MMX3 ZP, média das janelas de 300 frames sem a primeira):

| | e580574 | 742ed94 |
|---|---|---|
| `core=` | 11,5 ms | 9,6 ms |
| carga média | 100% | 95% |
| `skipped-draws` por 300 | 132 | 109 |
| `over-budget` por 300 | 168 | 181 |
| `draw=` | 3,9 ms | 4,5 ms |

`asleep=2` em todas as janelas. O ganho no core (1,8 ms) é maior que o
palpite de 1 ms. `draw=` sobe porque menos frames pulam o desenho; os frames
acima do orçamento não caem: o frame desenhado continua acima de 16,7 ms.

### E1. SPC700 em lotes de N linhas

**Situação.** O SPC700 é chamado 262 vezes por frame para rodar cerca de 20
opcodes de cada vez. Cada chamada troca a região de código quente e os dados
(RAM do APU, tabelas) e depois volta para o 65816.

**Estratégia.** No `HBLANK_END_EVENT`, chamar `S9xUpdateAPUTimer` só quando
`(CPU.V_Counter & (N-1)) == 0`, com N = 4 e N = 8 para comparar. O rebase
por linha (`CPU.Cycles`, `APU.Cycles`, `IAPU.NextAPUTimerPos`) continua em
toda linha. Os acessos da CPU às portas já sincronizam até o ciclo exato,
então a conversa CPU/APU não muda; os timers do SPC700 avançam dentro do
próprio laço. Sem estado novo (a decisão sai do `V_Counter`), o que mantém
savestate e rewind como estão.

**Cuidados.** (1) `IAPU.NextAPUTimerPosDiv10000 = NextAPUTimerPos / 1000`
passa a ver valores negativos e a divisão do C trunca para zero: usar piso,
senão o tick do timer anda um ciclo. (2) Com o idle skip do SPC700 ativo
(`aidle>0`) o salto vai até o limite da chamada, que muda com N: o estado
final é equivalente, não necessariamente idêntico. (3) O atraso máximo das
escritas no DSP sobe de 1 para N linhas emuladas (0,5 ms com N = 8), bem
abaixo do bloco do mixer.

**Validação.** Cenas douradas idênticas no Azahar (o vídeo não pode mudar);
contagem de escritas no DSP e hash do estado do APU iguais à base depois de
600 frames numa cena com `aidle=0`; ouvir MMX3 (MSU-1 e normal), um jogo
com A2 ativo e um jogo de handshake pesado (Star Ocean ou Tales). No
console: `apu=` e `core=` contra a base.

**Ganho / risco.** Se a hipótese de cache estiver certa, de 0,3 a 1 ms; se
estiver errada, perto de zero, e isso também é resposta. Esforço pequeno,
risco médio (áudio). Por isso vem logo depois do E0.

### E2. Conjunto quente contíguo e caminho lento fora de linha

**Situação.** Todo handler que acessa memória carrega, inline, o caminho
lento de registrador (`CpuSaveFastRegisters`, chamada, `CpuLoadFastRegisters`):
cerca de 50 dos 164 B de `OpA5M1` (com o literal pool), bem mais nos indiretos (`OpB7M1` 600 B, `OpB1M1`
512 B). Os handlers ficam na ordem do fonte, quentes misturados com frios.

**Estratégia.** Duas partes, commits separados:

1. Caminho lento em funções `noinline` do próprio `cpuexec.cpp` (uma para
   cada acesso: byte e word, leitura e escrita), chamadas pelo ramo
   improvável de `CpuGetByte`/`CpuGetWord`/`CpuSetByte`/`CpuSetWord` em
   `cpuexec-ops.h`. **Não usar o atributo `cold`**: ele compila a função
   como `-Os`, e o GCC 16.1 em `-Os` perde escrita em registrador global
   (A3). Conferir no disassembly que r9/r10 são recarregados na volta.
2. Com o histograma do E0, marcar os handlers que cobrem 95% das execuções,
   mais `S9xMainLoop`, `S9xDoHBlankProcessingWithRegisters`,
   `S9xDoHBlankProcessing` e `S9xUpdateAPUTimer`, com
   `__attribute__((section(".text.core_hot")))`. O `3dsx.ld` usa
   `*(.text.*)`, então funções com a mesma seção ficam contíguas dentro de
   cada objeto, sem mexer no linker script. Conferir no `.map` o tamanho e
   a contiguidade de cada bloco. Não usar o atributo `hot` (muda a
   otimização da função).

**Validação.** Bit-idêntico por construção: cenas douradas do Azahar,
testes de host, `size` de `cpuexec.o` antes e depois. Console: `core=`.

**Ganho / risco.** Depende do E0: grande se o conjunto quente hoje passa de
16 KB, pequeno se já cabe. Esforço médio, risco baixo.

**Feito (2026-12-26), as duas partes num commit.** Histograma completo da
represa (build normal): 95% das execuções em 102 handlers e 20,7 KB, 99% em
154 handlers e 34,2 KB, espalhados por 197 KB. Parte 1: seis funções
`noinline` em `cpuexec-ops.h` (byte e palavra, leitura e escrita, mais a
palavra na fronteira de bloco): 95% em 15,2 KB, 99% em 23,4 KB. Parte 2:
`CORE_HOT` (`core_hot.h`) manda a função para a seção de entrada `.text`,
que o `3dsx.ld` põe antes de `*(.text.*)`, então os blocos de todos os
objetos ficam juntos (melhor que a seção própria por objeto prevista
acima): 154 handlers (`cpuexec-hot.h`, gerado por
`tools/core-hot/hotset.py`) mais o caminho por linha, 31,2 KB em 8 páginas.
Histograma de 1.800 quadros idêntico ao da base.

**Console (2026-12-26, nightly 6d49c8b, modo Old, represa na água): sem
ganho.** Core 11,69 ms contra 11,15 da base, laço de opcodes 5,78 contra
5,36, dentro da variação de jogar. Código espalhado não era o gargalo. Os
modos de teste na mesma sessão (quadro desenhado, us): Old 11694; 268 MHz
com L2 9393; 804 MHz sem L2 6761; New 2870. A falta de L2 custa 2,3 ms em
modo Old (laço de opcodes 1,49, tiles 0,57, APU 0,20) e esse é o teto de
qualquer trabalho de cache; o resto é relógio. Fica no código porque não
piora nada medido e a parte 1 executa menos instruções (1,5% do laço no
Azahar); se um A/B com `[perf][work]` igual mostrar perda, tirar a parte 2.

Console na represa antes desta mudança (nightly 8413239, quadro desenhado,
descontada a medição): ppu 3,89 ms; laço de opcodes 5,36; APU 0,90; evento
de linha 0,67; DMA 0,22; HDMA 0,12. Contra o Azahar: 2,7 / 4,3 / 4,3 / 2,0
/ 2,7 / 1,1 vezes.

### E3. Base do estado em registrador (r8)

**Situação.** Cada handler abre carregando o endereço do struct da CPU do
literal pool (e o de `Memory` para `BlockIsRAM`): um ou dois loads por
opcode, e o literal pool de cada handler quente ocupa linha do D-cache.

**Estratégia.** `register ... asm("r8")` com o endereço do struct que já
junta `CPU`/`ICPU`/`Registers`, carregado em `CpuLoadFastRegisters`.
Constante, e r8 é callee-saved: não precisa de save/load em chamada para
fora. `BlockIsRAM` vira ponteiro dentro desse struct, como já são
`MemoryMap` e `MemorySpeed`.

**Ganho / risco.** 1 a 2 instruções por opcode de umas 40: de 0,1 a 0,3 ms.
Risco médio: é mais um registrador global num compilador que já errou com
eles; conferir o disassembly dos desvios (`OpF0`, `OpD0`, `Op80`) e rodar o
Azahar. Fazer depois do E2, que mexe nos mesmos arquivos.

### E4. Um limite só no laço principal

**Situação.** Depois de cada opcode o laço testa `CPU.Flags` e, em
seguida, `CPU.NextEvent`: dois loads, dois compares, dois saltos.

**Estratégia.** Um campo `CPU.EventLimit` = `NextEvent` quando `Flags` é
zero e um valor que sempre dispara quando não é; o laço compara só com ele
e o caminho de evento decide entre `S9xHandleFlags` e o HBlank. O campo é
recalculado em `S9xReschedule` e em todo ponto que escreve `CPU.Flags`
(levantar todos com grep antes de começar; um ponto esquecido é um NMI ou
IRQ perdido).

**Ganho / risco.** 3 instruções por opcode: cerca de 0,2 ms. Risco médio,
falha silenciosa (interrupção atrasada). Só depois de E1 a E3.

**Feito (2026-12-26).** `CPU.EventLimit` e `S9xSetEventLimit()` em
`cpuexec.h`; chamado em `S9xReschedule`, `CLEAR_IRQ_SOURCE`, `S9xSetIRQ`,
nas escritas de `NextEvent` do HTimer e no NMI ligado por $4200 em
`ppu.cpp`, no STP, depois de `S9xHandleFlags` e na entrada de
`S9xMainLoop` (cobre reset e estado carregado entre quadros). Laço: 11
para 8 instruções por opcode, 5 para 4 loads. O laço com SA-1 ficou como
era. Feito antes do E3 porque não depende dele. Conferência: o build
`-DPROBE_CORE_HIST` compara o campo com o que ele deveria ser a cada
opcode (`limit checked N times, out of date 0`) e imprime hash da RAM e
dos registradores do 65816 por janela. Azahar, represa: `cpu=` 1915 para
1865 us (2,6%; 2,1 ticks por opcode). Console: não medido.

### E5. Custo fixo do laço do SPC700

**Estratégia.** No `EXECUTE_ONE_APU_OPCODE`: ler o byte do opcode uma vez;
`S9xAPUCycles` em `uint8` (256 B em vez de 1 KB) se os valores couberem.
Manter `APU.Cycles` e `IAPU.PC` em registrador exigiria levar os handlers
do SPC700 para a mesma unidade e usar registrador global: não vale antes
de o `apu=` do E0 mostrar que o SPC700 passa de 2 ms.

**Ganho / risco.** Cerca de 0,1 ms. Risco baixo, bit-idêntico.

### E6. Ganchos do idle skip em todo acesso (micro)

Toda leitura faz `ldrb BlockIsRAM[bloco]` e um store condicional em
`CPU.WaitAddress`; toda escrita faz `CPU.WaitAddress = NULL`. São 2 a 4
instruções das 28 do caminho rápido, pagas mesmo em jogo sem idle skip.
Possível: só armar os ganchos quando o A1 está ligado para o jogo (segunda
tabela de opcodes sem eles). Dobra o código, o que briga com o E2. Deixar
para o fim e só se o E0 mostrar que o gasto é por instrução.

### E7. Visitas dentro da janela do core (medido, 2026-12-31: encerrado)

**Situação.** Os contadores do processador (chave de teste, nightly
1d2417d) dão 11,9 mil faltas de instrução por quadro desenhado na represa,
26% do tempo do core, e o modelo do cache com o rastro do mesmo código dá
de 4,6 a 5,6 mil. A cena confere (89 mil desvios nos dois) e nenhuma
política de troca fecha a conta. Dentro do core entram, por quadro, 1,6
despertar da thread do NDSP e 4,2 interrupções P3D, cada uma uma cadeia de
kernel, GSP, thread de eventos da libctru e a nossa `gpu3dsP3DThread`,
todos no núcleo 0 e todos encontrando o cache trocado.

**Estratégia.** Primeiro o número: a nightly seguinte mede o custo de cada
visita (linhas `[perf][pmu] wakes`) e alterna o carimbo do P3D entre a
thread e um callback da libctru. Se o custo por visita explicar a
diferença: carimbo por callback de vez, e depois olhar quantas listas de
comando terminam no meio do core. Se não explicar: tocar o fluxo de linhas
do rastro no console (diário de 2026-12-27).

**Resultado (afdf6c9, 2026-12-31).** O carimbo por callback tira 1% da
janela do core e entrou de vez. As visitas levam de 0,5 a 1,1 ms por quadro
desenhado, quase tudo trabalho necessário (áudio da libctru, fila do GPU);
explicam 2,7 mil das faltas de instrução e sobram uns 3 mil sem dono
(0,4 ms no máximo). Não vale outra rodada. Ver F abaixo: nesta cena o core
deixou de ser o limite.

## F. GPU no quadro 3D (aberto em 2026-12-31)

**Situação.** Represa do MMX3 com 3D ligado, modo Old: o quadro desenhado
gasta 12,4 ms de CPU e leva 15,3 ms, porque espera cerca de 3 ms em
`C3D_FrameBegin` pela GPU do quadro anterior (`gpuwait=`). A GPU leva
13,6 ms por quadro (`gpu=`) mais as transferências de tela, e só começa
uns 1,6 ms depois do `FrameBegin`. O período é o da GPU: com espera, tirar
tempo do core não baixa a carga. Os controles Auto já estão no mínimo.

**Regra de leitura.** Antes de mexer no core por causa de um log, olhar
`gpuwait=`: se passar de 1 ms por quadro desenhado, o limite é a GPU.

**Estratégia.** (1) Lista de preços na build atual: `GPU Cost Probe` do
menu, na represa em modo Old. (2) Cortar a peça mais cara mantendo a
imagem. Candidatos a medir, não decididos: passadas por olho, o que o olho
direito refaz, transferências de tela que não mudam, e o intervalo entre o
`FrameBegin` e a primeira submissão (trabalho de índice que não precisa do
buffer de comandos). (3) O que não couber vira campo de custo por modelo,
que é o #88 (3D: perfil de cena por modelo de console).

**Preços (8d7d16a, modo Old, jogando, Auto em Full; diário de
2026-12-31).** Base 14,0 ms; estéreo puro 11,7 (aí a espera some e os
quadros acima do orçamento caem de 80-96 para 9 em 240); olho direito
compartilhado 6,3; 3D desligado 5,4. Efeitos em Full: glow 1,0, blur 0,9,
sombras 0,2, grade e fade no ruído. Preenchimento dos tiles no estéreo puro
cerca de 4 ms, geometry shader 1,2. Meta: tirar 2 ms de GPU do quadro 3D.
O log do probe traz a lista de draws do quadro (68 em Full, 21 por olho).

**Não serve.** Encurtar o quadro pulado (não esperar a GPU nele): o
`paceFrame` não acumula crédito, o número de pulos não muda.

### F1. Recorte do que fica escondido (feito, 2026-12-31; no console rendeu pouco)

**Leitura da lista de draws.** Por olho: retângulos de profundidade; tela
sub (limpeza, sprites, BG1, caixa do BG2 mais ghosts, sombras); tela
principal (fundo, sprites, BG1, caixa do BG2, BG3 com 1914 vértices,
sombras, glow com 4 amostras e composição, color math); depois a tela:
papel de parede 400x240, quadro do jogo, avisos. Preços: vertex shader
cerca de 0,3 us por vértice, geometry shader e setup 0,19 us por quad,
pixel texturizado cerca de 10 ns (tile ou caixa de imagem pronta), pixel
sem textura cerca de 3 ns. O quadro é preenchimento: uns 9 dos 13,6 ms.

**O que estava sobrando.** Na represa o BG3 (a água) fica na prioridade
alta, todo opaco, com janela até a linha d'água. Na tela principal os
sprites, o BG1 e a caixa inteira do BG2 eram pintados e a água pintava por
cima. O PICA não tem teste de profundidade antecipado: pixel escondido
paga inteiro.

**Feito** (`source/cover_scissor.h`, 9 casos de teste):

- *Recorte de cobertura.* Por tela e por olho, procura um BG que pinta um
  retângulo de ponta a ponta: uma seção só naquela tela, tiles comuns,
  todos opacos, o plano mais baixo dos tiles (lido dos vértices, não do par
  nominal do BG) acima de alguma camada, janela ausente ou passando linhas
  inteiras. As camadas cujo plano mais alto fica abaixo dele desenham com o
  retângulo recortado (scissor invertido). Camada com seção que não é de
  tiles comuns (Mode 7) nunca conta como escondida. Fora do render 2x, da
  largura hi-res e da pré-visualização do editor.
- *Papel de parede.* O retângulo do quadro do jogo é recortado do papel de
  parede. Só na tela de cima em largura normal: o modo Wide (framebuffer
  de 800) e a tela de baixo não dão para conferir no Azahar e ficaram de
  fora.

**Como ler no próximo log.** `[perf][flush] ... cut draws= kpx=`: com a
cobertura valendo, bem mais draws que os 2 do papel de parede. Depois
`gpuwait=`, `gpu=` e a carga contra a afdf6c9 parado na represa (gpu
13,6 ms, gpuwait 2,9 ms, carga 90 a 91%). O probe ganhou os passos 13 (sem
o recorte de cobertura) e 14 (papel de parede inteiro): cada um menos a
base é o preço do corte. Estimativa antes de medir, com a água em 83% das
linhas: 1 ms ou mais da cobertura e de 0,3 a 1,1 ms do papel de parede.
É a primeira vez que o scissor invertido roda no console (o normal já
rodou, no passo sem preenchimento do probe).

**Resultado no console (25b7809, modo Old, jogando).** O recorte vale:
`cut draws` 6,3 a 6,9 e `kpx` 371 a 408 por quadro da janela, uns 8
draws e 480 mil pixels de retângulo por quadro desenhado. No ponto do
Jorge a água cobre a tela principal inteira. O ganho não aparece: passo
13 (sem o recorte) 13,71 ms contra 13,55 da base, passo 14 (papel de
parede inteiro) 13,88, com os passos vizinhos variando 0,3 ms entre si.
No máximo 0,3 ms somados, não o 1 a 2 ms estimado.

**O que isso corrige na lista de preços.** O "pixel texturizado a 10 ns"
saiu de tiles (passo 6 menos passo 10) e foi aplicado a quads grandes. A
caixa da imagem pronta tem 57 mil pixels por olho e recortá-la inteira
não rendeu 0,3 ms: num quad grande o pixel custa no máximo uns 2 a 3 ns,
como o sem textura. O que o passo 10 tira (4,7 ms neste log) é custo por
tile pequeno, cerca de 1,2 us por quad, não por área. Consequência: o que
baixa a GPU é desenhar menos quads pequenos, não menos área. As
constantes do `layer_scratch.h` (9 ns por pixel da caixa) estão altas
para a caixa, então a decisão de quais camadas ganham imagem pronta deve
estar recusando camadas que pagariam (o BG3 da água são 957 tiles
desenhados quatro vezes por quadro). Próximo passo: medir o preço de um
quad grande texturizado num passo próprio do probe e refazer essa conta
antes de mexer.

**Releitura do mesmo log, com a lista de draws (2026-12-31, tarde).** A
conclusão acima supõe que o scissor invertido tira o preenchimento no
console, e isso nunca foi medido. A lista de draws do log mostra o que
ficava debaixo da água na tela principal, por olho: sprites (122
vértices), BG1 (288), a caixa do BG2 e os dois ghosts do blur dela. São
dez caixas de tela cheia por quadro sob o recorte, e o quadro com e sem
ele difere 0,16 ms. O passo 4 (sem blur) tira oito caixas e rende 0,87 ms.
As duas leituras que sobram: (A) caixa grande custa pouco, de 0,1 a
0,2 ms, e não há o que ganhar ali; (B) o teste invertido não poupa nada
no PICA e o recorte nunca valeu. O teste normal poupa com certeza: foi
ele, num pixel, que tirou 4,7 ms no passo 10. As contas de preço por
tile e por pixel feitas com este log não fecham entre si (o passo 8, 2D,
sai mais barato do que qualquer par de preços que explique o passo 6), e
o Jorge estava andando: a contagem de tiles muda de passo para passo.

**Feito em seguida (recorte por retângulos mantidos).** O draw recortado
roda uma vez por retângulo que o recorte deixa da tela (`cover_complement`,
até quatro), cada um sob o scissor normal, e não roda quando não sobra
nada (cobertura de tela inteira com deslocamento zero). Lista longa que
teria de ser enviada mais de uma vez fica no invertido
(`cover_use_keep`: no máximo 48 vértices repetidos). Com deslocamento
inteiro (modo Stepped) as colunas da cobertura são exatas, sem o pixel de
folga de cada lado. O papel de parede usa o mesmo caminho: de dois a
quatro retângulos em volta do jogo. No ponto do Jorge a cobertura é a
tela inteira menos uma faixa da largura do deslocamento do BG3: um
retângulo, um passe, os mesmos vértices de antes.

**Como ler no próximo log** (parado na represa, 3D ligado, modo Old):

- passo 13 menos passo 0: o que o recorte poupa agora.
- passo 15 menos passo 0: o que o jeito novo ganha do invertido. Igual ao
  de cima e acima de uns 0,5 ms: leitura B, o invertido nunca poupou.
  Os dois perto de zero: leitura A, caixa grande é barata, e o alvo volta
  a ser a quantidade de tiles.
- passo 16 menos passo 0: um passe a mais do BG3 por olho. Dividido por
  duas vezes os tiles dele (`opaque-tiles`), é o preço inteiro de um tile
  (vértice, geometria e preenchimento). Com ele e o preço da caixa dá
  para refazer as constantes do `layer_scratch.h` e saber se a água pela
  imagem pronta paga.
- `[perf][flush] ... skip=`: draws recortados que nem foram feitos.

**Log da caf0fb4 no console (2026-12-31, noite).** Mesmo ponto, 17
passos. O que saiu, em ms de `gpu=`:

| configuração | caf0fb4 | 7239cd3 | 25b7809 |
|---|---|---|---|
| camadas e papel de parede pelo invertido | 13,34 (passo 15) | 13,54 (base) | 13,55 (base) |
| camadas sem recorte | 14,52 (passo 13, papel em dois passes) | 13,82 | 13,71 |
| papel de parede sem recorte | 13,45 (passo 14, camadas por retângulo) | 13,50 | 13,88 |
| camadas por retângulo, papel em dois passes | 14,49 (base) | | |
| camada de cobertura duas vezes | 14,57 (passo 16) | | |

- **Leitura A confirmada.** As camadas escondidas sob a água, recortadas
  por um retângulo fino sob o scissor normal (o que comprovadamente tira
  preenchimento), rendem o mesmo que sob o invertido: de 0,0 a 0,3 ms.
  Caixa de tela cheia escondida é barata. O recorte fica, porque não
  custa, mas a linha está esgotada: não há milissegundos ali.
- **Dois passes custam.** Onde o papel de parede saiu em dois draws (um
  por faixa ao lado do jogo) o quadro ficou cerca de 1 ms mais caro do que
  com o mesmo recorte pelo invertido ou sem recorte nenhum: passos 0 e 13
  contra 14 e 15, e a carga acompanha (102% e 101% contra 99% e 98%). São
  dois draws a mais por quadro, seis vértices cada, os mesmos pixels. Não
  sei a causa. `cover_use_keep` passou a aceitar no máximo um retângulo:
  nenhum (o draw não é feito), um (scissor normal), dois ou mais
  (invertido, como na 25b7809).
- **O draw que não é feito funciona no console.** `skip=1.4` por quadro
  nas janelas dos passos sem deslocamento (passe direito compartilhado e
  3D desligado).
- **Passo 16 não fechou.** A água duas vezes por olho subiu `gpu=` 0,08 ms
  e a carga 1,6 ms (`gpuwait` de 3,2 para 4,4 ms, quadros acima do
  orçamento de 81 para 179). `gpu=` conta do primeiro envio do quadro ao
  último P3D e, com a carga acima de 100%, não separa GPU de espera. O
  preço de um passe da água segue sem número; pela carga, perto de 0,8 ms
  por passe.
- **Ruído.** Entre os três logs o mesmo passo varia até 0,8 ms (passo 4:
  12,68, 12,12 e 12,93). Diferença abaixo de 0,5 ms num passo só não
  decide nada neste ponto; o que valeu aqui foram dois passos apontando
  para o mesmo lado, repetidos na carga.

**Deixado de lado, em ordem de interesse:**

- Não refazer a limpeza da caixa de imagem pronta quando a camada é toda
  opaca (cerca de 0,25 ms).
- Estender o cull por tile com a faixa de linhas da cobertura (tira o
  custo de vértice dos tiles escondidos das camadas sem imagem pronta).
- Recortar também os draws de sombra (os quatro lotes de sprite por tela)
  e a construção da imagem pronta dentro do retângulo.
- Pular a limpeza do fundo sob uma cobertura de tela inteira.
- Estêncil de janela refeito no olho direito; `gpu3dsClearScreen` por
  quadro debaixo do papel de parede.
- Levar a decisão e o flush dos VBOs para antes do `FrameBegin` (0,3 a
  0,9 ms; a escrita de índices não pode ir, o IBO não tem dois buffers).
- Papel de parede recortado no modo Wide e na tela de baixo: a conta é a
  mesma com a escala do framebuffer, falta um jeito de conferir.
- Não esperar no `FrameBegin`: exigiria citro3d alterado. Risco alto.
- Submeter o olho esquerdo antes de montar o direito: com glow ligado a
  lista já é partida por olho, não há o que ganhar.

### Não fazer agora

- **Despacho encadeado por tail call (`musttail`)**: economiza o retorno,
  mas põe o teste de evento em 564 handlers e apoia tudo num recurso novo
  do GCC junto com registradores globais. Só com o E0 provando que o
  retorno pesa.
- **SPC700 em outra thread**: o syscore do Old 3DS já é disputado pelo
  mixer e pelo FLAC, e a sincronia de portas viraria trava.
- **`-Os`, `-flto`, `-ffast-math`**: ver A3 e a lista abaixo.

---

## O que NÃO fazer (verificado)

- Divisão por 1000 no timer da APU: `-O3` já gera multiplicação; zero
  `idiv` em `apu.o` e `cpuexec.o`.
- Inline do dispatch de registradores em `CpuGetByte`: o custo é o
  save/load dos registradores globais r9-r11, obrigatório em qualquer
  chamada para fora do TU.
- `-flto`: o GCC não aceita variáveis globais em registrador entre
  unidades LTO. O equivalente manual é mover callees quentes para headers.
- `-ffast-math`: o experimento de determinismo do rewind depende de estado
  bit-exato.

## Ordem sugerida

1. Medir no console o lote de 2026-11-05 (menu, MSU-1 com FMV).
2. B1 (medição primeiro) e B2, juntos numa branch: validáveis no Azahar,
   risco baixo-médio.
3. A3, porque é só medir.
4. A1, a única mudança com chance de alterar a sensação de velocidade, com
   toggle por jogo e começando OFF.
5. O resto conforme a vontade.

**Core no Old 3DS (2026-11-13):** E0 (medir) primeiro e sozinho; depois E1,
E2 parte 1, E2 parte 2, E3, E4, E5, nessa ordem, reavaliando a cada número
do console. E6 só se o E0 apontar custo por instrução. O E7 fechou em
2026-12-31. Desde então a frente aberta é a F (GPU no quadro 3D): com 3D
ligado o core não é mais o limite.
