# Fork history — releases and issue ledger

The dev journal's long-term memory (CODING_STANDARD §12): the release
timeline with what shipped, and every issue with how it was resolved (or
where it stands). Full release notes live in [CHANGELOG.md](../../CHANGELOG.md);
day-by-day detail lives in the monthly journal files. Update this ledger
whenever an issue opens or closes.

## Release timeline (fork)

Upstream (matbo87) history ends at v1.61 — see CHANGELOG.md. The fork's own line:

* **Stable 2026-08-13 (efb1096)** — Scene Profiles (PPU-signature capture,
  auto-switch with hysteresis + lerp, #23); Edge Cleanup Off/Trim/Zoom
  (#11); focus zone + Fade/Haze/Blur refinements (#8, #25); ghost blur vs
  color-math fix (dest alpha is the color-math mask); right-eye filter and
  Enhanced Resolution fixes (#9).
* **Stable 2026-08-14 (a9813db)** — ZIP ROM loading (#5); MSU-1 FLAC
  (#4); MSU packs as virtual entries + background dir refresh (#6, blue
  entries #29); 3D Tools block (#30–#33).
* **Stable v2.0 (2026-08-31, 21481ff)** — the nightly line promoted:
  rewind v2 (minutes of history via page deltas #37, hold-to-rewind +
  timeline, REWIND menu section, Enabled/Disabled frees the ring #39);
  MSU-1 audio read-ahead thread (#55) and the Old-3DS speed regression
  double-fix (#54); 3DS Mode (#16); lid-sleep seamless resume (#45);
  **self-updater** (#64) — first OTA in the fork's history.
* **Nightlies 2026-08-31 (f790cb6 → 0bad928)** — the 3D block: whole-pixel
  shifts + Slider Response option (#65); per-priority BG depth, shader-side
  (#60 A+B); the 3D Stereo tab + live editor: spotlight, real-time gauges,
  Y peek, pause-caption restore (#61); sprites split into four priorities
  (#60).
* **Stable v2.1 (2026-09-05, 254369f)** — the 3D block promoted after Jorge's
  hardware pass ("ficou muito bom"): per-priority depth (#60), live editor
  (#61), Slider Response (#65), Fill Priority Gaps (#70), per-priority
  effects + Blur Quality Auto/Full/Light with adaptive hysteresis (#71),
  dimmed/hidden unused rows, .3d keyed by ROM title with migration,
  update mid-game with in-session reload (#66, #73), dialog sizing.
* **Stable v2.3 (2026-09-26, 3ae0954)** — Mode 7 perspective closed (#62); sprites
  on the ground retired (#76); 3D tab decluttered with SELECT help; Old
  3DS stutter work (#59): SRAM autosave on a worker thread, rewind delta
  encode on a worker, raw ring freeze, buffered log with a 1 s drain;
  Blur Auto starts in Light, gains "Auto, Off under load"; rewind
  patience "Idle frames only"; SRAM/savestate hardening, OAM
  appearance-only invalidation, snapshot workspace (#78, #79); crash
  fixes (post-update exit, caching indicator on an empty list); dead
  ground-sprite code and the redundant Mode 7 Depth Mode removed.
* **Stable v2.7.2 (2026-12-26)** — Old 3DS performance, closed before the
  work on the SNES core starts. The idle-loop skip acts with an IRQ
  pending behind the I flag and the SPC700 sleeps while its program only
  waits (Megaman X3). On the graphics side of the drawn frame: cache
  flushes straight to the kernel (57 us a call against 115), the glow's
  scratch vertices reused, the per-tile cull loop in whole numbers with
  a per-row window map (1.33 to 0.57 ms an eye). Megaman X3 Zero Project
  dam, New 3DS in Old mode: about 274 frames drawn of 300 against 188.
  `[perf][flush]` and `[perf][eye]` log lines; a freeze that ends by
  itself keeps its log. Open: #91 (MSU-1 freezes for seconds and comes
  back), cause unknown.
* **Stable v2.7.1 (2026-11-12)** — Follow-up to the performance release,
  again from console logs. Fix for a whole-console freeze (a split
  command list stayed in the CPU cache), found by a new stall watchdog;
  the log of a frozen session now survives the restart. Layer scratch
  image (a background drawn many times a frame is drawn once and reused),
  shadow and glow draws through one identity index list, cache flush
  calls only for what a submitted draw reads, built with -O2. Blurred
  layers with split depths no longer share one index range.
* **Stable v2.7 (2026-11-10)** — The performance release, driven by the
  console's own numbers (the `[perf][frame]` line gained `gpu=`, `flush=`,
  `gpuwait=`, `draws=`, `verts=`, `culled=`; the GPU Cost Probe switches
  one piece of the render off every 5 s): Skip Idle Loops (the 1.43 CPU
  and SPC700 idle detection re-done, per game), fade/haze and the blur
  ghosts in one pass per layer instead of one per depth group, the tile
  vertex shader trimmed, BG occlusion and window culls, the Auto quality
  tiers reacting to GPU pressure, the partial end-of-frame cache flush,
  OAM writes deferred per layer, the packed tile lookup. A Performance
  section in the game settings with one Effects Quality picker. Mode 7
  Effects by Distance fogs the plane for the first time. Menu no longer
  re-renders the paused screen on slider jitter in every tab.
* **Stable v2.6 (2026-11-04)** — The Effects tab (#77 closed): glow as a
  bright-pass bloom (whole screen or marked rows/palettes, quarter-res
  Spread target with per-eye Persistence, Threshold Relative to the
  palette's bright, Quality Auto crossfaded), output colour grade, Shadows
  and Glow Enabled switches, Jorge's defaults, the scene-profile block
  shared with 3D Stereo, Send Screenshot to GitHub, a `[perf][frame]` line
  with per-phase CPU time (the field answer: the core is the cost, not the
  effects). MSU-1: a play write while playing no longer restarts the
  track. Menu: the preview no longer re-renders on slider jitter.
* **Stable v2.5 (2026-10-15)** — Drop shadows per depth row in 3D (#77, the
  shadow part): the caster drawn once more at the receiver's depth plane
  with an EQUAL depth test before colour math (the depth buffer already
  holds the visible surface's plane; v1-v3 by redraw, stencil and alpha
  mask fell on the console); the receiver is the gauge behind, every row
  sharing it; Shadow X/Y, Opacity, Fade by Distance, Soft Edge (Light /
  Full), Shadow Quality (Full / Auto / Auto, Off under load, driven by
  the Blur Auto verdict with a 30-frame fade), Shadow Color, per profile;
  a Shadows row spotlights its layer and the block's gauges preview live;
  Stretch and Small Sprites Only built and removed (anchor jitter; spans
  missing on the main screen); a marked row the scene does not draw costs
  nothing; `[perf][frame]` reports shadow draws, Soft Edge level and the
  rows mask; Send Log header carries the clock mode. Jorge's console:
  Mario World 72–76 %, MMX3 water stage 93–105 % (the stage, not the
  shadow). Issues #84–#88 opened; #86 (upstream sync) next.
* **Stable v2.4 (2026-09-27, 6b5abc4)** — Send Log / Send Crash Dump to GitHub from
  the menu, driven by `github.env` on the SD (#80, closed; follow-ups
  #81–#83); the session log leaves the emulation thread (spool + writer
  thread, #59 source 1); DMA: same-bytes VRAM uploads skip the flush and
  the loop, OAM upload by words (#79 item 3); sprite line lists built per
  line range (and the boot-screen regression it caused, fixed the same
  day); Mode 7 char → map-position index replaces the per-frame tilemap
  walk (#79 item 1); rewind load without fmemopen; `[perf][frame]` and
  the `-DPROFILE_LOG` profile build for console numbers (Old 3DS: Mario
  Kart at 95–99 % load); Azahar probes for DMA and section timing; sig
  log throttle; Zelda MSU transition garbage documented on #56.
* **Stable v2.2 (2026-09-06, a26c295)** — Auto Save / Auto Load (#72); Blur Light
  steady per eye (blurred backgrounds no longer wobble); Blur Auto
  warm-up; post-update exit crash fixed from the Luma dump (background
  directory sweep vs. sdmc unmount) plus exit-path hardening; MSU-1
  resumes with music; MSU-1 pack resume keeps the browser at the pack's
  parent; SAVESTATES section global; Azahar validation harness (#69) and
  `.elf` on every release.

## Issue ledger

Published 2026-09-12: `e7b3e5c` delivered the first #78/#79 batch;
`1e72a38` added buffered logging; `32130cc` fixed disabled-layer checkbox
visibility under Hide Unused (CI `34669950832` green, CIA/3DSX/ELF published).
See [implementation status](../testing/optimization-78-79.md) for limitations
and pending hardware evidence. These deliveries do not close #78/#79/#63.

| # | Título (curto) | Estado | Resolução / situação |
|---|---|---|---|
| 1 | KI Arcade MSU-1 lento em hardware | ABERTA | Plano: probe caça-loops (histograma de PC nas duas CPUs), junto com #57 e #63 round 2 |
| 2 | Super Road Blaster: flicker residual de FMV | ABERTA | Wave 2 do MSU-1 corrigiu bit swap e gaps de áudio; os flickers de transição ficaram |
| 3 | Auditoria do Makefile (classe stale-object) | ABERTA | Fix pontual dos .d de subdiretórios já entrou (2f8736f); auditoria completa pendente |
| 4 | MSU-1 FLAC | FECHADA | Fallback `-N.flac` + tag `MSU1_LOOPPOINT`, decode em tempo real (Stable 2026-08-14) |
| 5 | ROMs em .zip | FECHADA | Loader descompacta o primeiro ROM; saves keyed pelo basename do zip (Stable 2026-08-14) |
| 6 | Cache de diretório esconde pastas novas | FECHADA | Refresh em background + pastas MSU viram entrada virtual única (Stable 2026-08-14) |
| 7 | Wallpaper deveria ficar no plano da tela | FECHADA | Fundo desenhado com depth 0 fixo (sem ±IOD) |
| 8 | Fade/Haze/Blur por camada | FECHADA | Efeitos atmosféricos relativos à zona de foco (Stable 2026-08-13) |
| 9 | 3D quebrava ao alternar Enhanced Resolution | FECHADA | SNES_MAIN_RIGHT faltava no dirty clear do render2x |
| 10 | Linha extra no menu (BG Opacity) | FECHADA | Espaçamento corrigido |
| 11 | Artefatos de borda do parallax | FECHADA | Edge Cleanup Off/Trim/Zoom; depois virou game-global (nightly 590d8d1) |
| 12 | Rewind | FECHADA | v1: snapshots (24s New/4s Old); v2 via #37 chegou a minutos |
| 13 | Fast forward | FECHADA | Toggle + hold hotkey |
| 14 | Macros de toque na segunda tela | ABERTA | Backlog |
| 15 | Revisitar defaults do 3D | FECHADA | Defaults ajustados (BG2=-2, BG3=-1) |
| 16 | Controle de overclock (New 3DS) | FECHADA | 3DS Mode: New 804MHz+L2 / Old 268MHz preview |
| 17 | Linhas extras na aba Controls | FECHADA | Corrigido |
| 18 | Verificar efeitos por camada | FECHADA | Auditoria confirmou corretos (por camada de fato) |
| 19 | Troca de porta P1/P2 | FECHADA | Swap no menu + notif |
| 20 | Mensagem de pause muito à frente | FECHADA | Overlay a 1 camada do maior pop-out (não IOD máximo) |
| 21 | Efeito 3D em degraus | FECHADA | Física do parallax: d+1 níveis (2d+1 com Enhanced 2x); documentado; #65 refinou |
| 22 | Força do 3D: níveis ou range maior | FECHADA | Escalas >1.0 dão artefatos em hardware; mantido 1.0 (constante de tuning fica) |
| 23 | Perfis 3D por cena | FECHADA | Assinatura PPU + word de VRAM + byte WATCH; captura com máscara aprendida (Stable 2026-08-13) |
| 24 | Crédito Tyler Sanders | FECHADA | Creditado no README |
| 25 | Depth Blur perdia força com 3D | FECHADA | Ghost passes com blending próprio (dest alpha preservado = máscara do color math) |
| 26 | Hacks widescreen | ABERTA | Backlog |
| 27 | Multiplayer local (2 consoles) | ABERTA | Backlog |
| 28 | FPS cap de FMV | FECHADA | Documentação: pacing pula só render/GPU; custo de emulação+streaming é irredutível |
| 29 | Packs MSU em azul + zip dentro do pack | FECHADA | Stable 2026-08-14 |
| 30 | Tools: Set as Global Default | FECHADA | Escreve default.3d (só o look global) |
| 31 | Tools: Copy 3D Settings From | FECHADA | Importa o look; perfis/WATCH ficam |
| 32 | Tools: Backup/Restore 3D | FECHADA | Snapshot oculto em .stereo3d-bak |
| 33 | Tools: diagnóstico do matcher | FECHADA | "Scene Matcher Info" ao vivo |
| 34 | Re-captura guiada de telas | ABERTA | Backlog |
| 35 | Overclock do SNES emulado | ABERTA | Backlog |
| 36 | Rewind v2: input-replay + greenzone | FECHADA | Experimento de determinismo passou (A=B=C), mas a rota de page-deltas (#37) entregou o objetivo; input-replay arquivado |
| 37 | Rewind: deltas de página | FECHADA | Deltas backward contra keyframes: ~1.5min New / ~1min Old na mesma memória |
| 38 | Cheat: prettify calculado e descartado | ABERTA | Bug menor de UI |
| 39 | Ring do rewind nunca liberado | FECHADA | rewind3dsFinalize + setting Enabled/Disabled (libera 24MB) |
| 40 | Ring de prefetch MSU nunca liberado | FECHADA | Liberado no msu3dsNdspUninstall |
| 41 | Pares copy-paste divergindo | ABERTA | Refactor pendente |
| 42 | Timeline: filmstrip auto-regenerável | ABERTA | Parcial: visual pass entregue; self-healing/materialize-on-A pendentes |
| 43 | Diálogo independente do menu | ABERTA | Refactor de UI (backdrop como parâmetro) |
| 44 | Framework de telas | ABERTA | Aguarda o 3º consumidor (YAGNI) |
| 45 | Old 3DS: tela escura pós-tampa | FECHADA | Resume seamless no APT sleep/wake (c949cf9) |
| 46 | msu2flac | FECHADA | Ferramenta de conversão de packs entregue |
| 47 | rom2zip | FECHADA | Ferramenta de compactação entregue |
| 48 | Auto updater (proposta original) | FECHADA | Duplicata: superada pela #64 entregue |
| 49 | Compactador unificado distribuível | ABERTA | msu2flac + rom2zip num pacote para usuários |
| 50 | Capture Patience default 8s no Old | FECHADA | Default ajustado |
| 51 | MMX3: ~10s de queda ao voltar do menu | FECHADA | Rodada de áudio #54/#55 (budget do syscore + capturas lock-free) |
| 52 | Áudio fora de ritmo (MMX3 sem MSU) | FECHADA | Mesma rodada: budget do syscore por jogo (30%/45% só com MSU-1) |
| 53 | Micro-stutter no loop FLAC | FECHADA | Read-ahead (#55): loop seek saiu do hot path |
| 54 | Regressão de velocidade no Old (SMK) | FECHADA | Duas causas por profiling: reuse de vértices M7 restaurado + budget do syscore por jogo |
| 55 | Calibrar syscore/decode MSU | FECHADA | Thread produtora com ring ~2s; mixer só copia; capturas sem lock |
| 56 | Zelda ALTTP MSU: FMV corrompido | ABERTA | Diagnóstico completo: HDMA ch6/7 → $2126/$2128 (letterbox por window) não aplicado no path de FMV; NÃO é tearing de DMA. Correção pendente (meio período) |
| 57 | DBZ Hyper Dimension lento (SA-1) | ABERTA | Speedhacks aplicam ("SKIPPED bytes differ" era alarme falso); falta idle-loop — probe caça-loops planejado |
| 58 | Edge Cleanup por cena com "Global" | ABERTA | Parcialmente absorvida: edge virou game-global; revisar se o por-cena ainda é desejado |
| 59 | Stuttering progressivo no Old | ABERTA (3 de 3 fontes atacadas; log fora da thread de emulação na v2.4) | Relatos históricos: capturas de 20ms e autosave de 225–259ms, além de logs por linha. Buffering de logs entregue em 1e72a38; storms de assinaturas, picos de rewind/SRAM e novas medições no console pendentes. Não são novos benchmarks |
| 60 | Profundidade por PRIORIDADE (rcmz) | FECHADA | ENTREGUE nas nightlies: cascata de 4 tiers no shader, BGs P0/P1 + sprites Prio 0-3, zero draws extras; aguarda validação em hardware p/ fechar; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 61 | Editor 3D ao vivo (rcmz, harmônico) | FECHADA | ENTREGUE: aba 3D Stereo, spotlight por prioridade, gauges em tempo real, Y peek, caption restaurada; aguarda validação p/ fechar; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 62 | Perspectiva real no Mode 7 | FECHADA (Stable v2.3) | perspectiva por scanline (fator no w do vértice + mad no shader dos tiles, k só na camada de Mode 7), gauge Mode 7 > Perspective, M7PERSP no .3d; céu do 2P corrigido (flush antes do commit); validado pelo Jorge no hardware 2026-09-06 ('foi'); pendente: benchmark no Old e vértice direito transladar |
| 63 | SuperFX: série aplicada; validação e Star Fox | ABERTA | Três fx* confirmados idênticos a ef11ac0, via 738dbc5. Switch/fetch já entregues; porcentagens históricas não são novas medições. Cobertura ampliada, profiling e investigação de idle loops com #57 pendentes |
| 64 | Updater integrado | FECHADA | Entregue e validado em hardware (primeira OTA do fork): curl+mbedtls, worker thread, canais isolados, janela de 10min no auto-check |
| 65 | Deslocamento fracionário racha camadas | FECHADA | Causa-raiz: slider contínuo × arredondamento por seção; fix: roundf por camada + edge crop coerente + opção Discrete/Continuous; aguarda validação p/ fechar; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 66 | Update falha com jogo carregado | FECHADA | Proposta na issue: savestate temporário no SD → liberar ROM → update → reload no fim/erro; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 67 | 3dsmain.cpp virou monólito | ABERTA | Decompor em módulos, 1 por PR; começar pelo loader/saver .3d (destrava testes do parser) |
| 68 | Core legado sem rede de proteção | ABERTA | Caracterização nos pontos tocados: funções puras testadas p/ macros de stereo, harness de hash determinístico p/ bisects |
| 69 | Funil de validação = 1 humano + hardware | FECHADA | Harness de screenshot-diff no Azahar, savestates versionados, checklist de hardware; PROBE_FORCE_SLIDER via EXTRA_DEFINES já entregue; harness + checklist + §13 entregues, Stable v2.2 (2026-09-06) |
| 70 | Gap entre prioridades de um BG (buraco do pilar MMX3) | FECHADA | ENTREGUE: 'Fill Priority Gaps' (default ON) — extensão nas fronteiras (2 direções + hires); validada no state do pilar; falta A/B do Jorge no hardware p/ fechar; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 71 | DBZ Super Butoden 2/3 lento com blur/névoa (New e 3DS Mode) | FECHADA | 3 rodadas: fusão de grupos por resultado, fill por-chamada, bases compartilhadas por tint (4→3 passes) + opção Blur Quality Light (1 ghost alternado); 'Old' = 3DS Mode; névoa = flicker do jogo; aguarda reteste do Jorge; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 72 | Auto Save / Auto Load com a linha do tempo, sem castigar o SD | FECHADA | ideia pós-v2.1: retomar com pergunta, fita do rewind persistida na saída (opt-in), gravação só em eventos calmos e atômica; entregue (opção global, gatilhos menu/HOME/tampa/saída, load no boot); fita do rewind persistida fica para depois; Stable v2.2 (2026-09-06) |
| 73 | Update com jogo aberto falha (malloc); fluxo: fechar, atualizar, recarregar na sessão | FECHADA | buffer SOC reservado no boot; jogo descarregado durante o download e recarregado do .update.frz na mesma sessão; log do heap; aguarda reteste; validado por Jorge no hardware, Stable v2.1 (2026-09-05) |
| 74 | Blur como pós-processo por camada (investigação) | ABERTA | ideia do Jorge 2026-09-06; custo seções×1 + quads em vez de seções×3; bloqueios: VRAM (alvo reciclado por olho), profundidade/color math na composição, por prioridade |
| 75 | UI: passada de design (TTF, espaçamento, transições, ícones) | ABERTA | referência pocket-stack; sem runtime JS (decisão 2026-09-06); depois do Mode 7 |
| 78 | Auditoria de otimização Old/New 3DS | ABERTA | Erros de SRAM/savestate, workspace de serialização, Mode 7, citro3d e segunda rodada com logs em buffer fixo; testes host/ARM e RGB/savestates exatos no Azahar. Demais investigações e medições no console pendentes |
| 79 | Otimizações do core e render básico | ABERTA | Primeira rodada: invalidar listas OBJ somente por geometria, preservando flush; testes de atributos/posição e A/B visual. Índice Mode 7, DMA, mixer, dispatch e tiles ainda não implementados |
| 80 | Enviar o log de sessão para o PC pela rede | FECHADA (Stable v2.4) | Send Log / Send Crash Dump to GitHub via github.env no SD (token fine-grained + URL de comentários da issue); validado pelo Jorge no Old 3DS (comentários na #80); restos em #81–#83 |
| 81 | Envio GitHub: log inteiro e escolha do arquivo | ABERTA | continuação da #80: vários comentários ou Gist; logs de sessões anteriores; confirmação com tamanho |
| 82 | Verificar o certificado TLS da api.github.com | ABERTA | updater e envio rodam com VERIFYPEER=0; embutir a cadeia raiz (CAINFO_BLOB) ou pinning; medir handshake no Old |
| 83 | Envio de log para servidor próprio (LAN/nuvem) | ABERTA | proposta original da #80; POST cru para URL configurável, receptor em tools/ |
| 77 | 3D: sombra por linha de profundidade (e glow) | FECHADA (Stable v2.6) | v4 por depth EQUAL no plano do receptor; Opacity, Fade, Soft Edge, Shadow Quality; Stretch e Small Sprites Only removidos; glow por luminância, Spread a 1/4 de resolução, Persistence por olho, Threshold Relative, Quality Auto com crossfade; cor na saída (sat/con/bri); aba Effects com perfis; Send Screenshot; chaves Enabled por bloco; defaults do Jorge |
| 84 | Mostrar o changelog no emulador (opção após atualizar) | ABERTA | pedido 2026-09-27 |
| 85 | Editor 3D: prévia do blur em Full, não no tier do Auto | ABERTA | pedido 2026-09-27 |
| 86 | Sincronizar com o upstream matbo87 | ABERTA | vblank pacer, tile cache 2 bancos, rcheevos, SuperFX ASM; plano de merge na issue; próximo depois do bloom |
| 87 | 3D: sombra achatada ao horizonte no plano de Mode 7 | ABERTA | quarta melhoria da lista do #77; uniform (h, k) no shader, só receptor Mode 7 |
| 88 | 3D: perfil de cena por modelo (New / Old) | ABERTA | fallback para perfil sem modelo; critério pelo clock efetivo, não pelo modelo; depois do bloom e do #86 |
| 90 | Widescreen hack: BGs e Mode 7 até 373 px | ABERTA | desenho opt-in por jogo, limitações do bsnes-hd; decidir antes/depois da estável |
| 89 | 3D: sombra "sempre" (tudo atrás) ou só na camada anterior | ABERTA | modo "sempre" = uma passada com depth LESS no plano do caster; picker Shadow Lands On |
| 91 | MSU-1: o jogo congela por segundos e volta sozinho | ABERTA | visto na nightly 84c202d em modo New (2 vezes, 11,7 s e 3,6 s); só o registro do vigia sobrou: main dentro do core, mixer esperando a trava; causa desconhecida; esperar o log de uma build a partir de 6856f3a |
