# CTS4P — Co-op The Sims 4 Players

Mod que deixa dois ou mais jogadores no **mesmo mundo do The Sims 4**: cada um controla os próprios Sims, o host simula e o convidado vê tudo em tempo real. Suporta **4 modos de conexão** direto pelo painel dentro do jogo (tecla `INSERT`):

1. **Convite rápido (padrão, sem servidor e sem VPN):** o host clica em **Criar convite** e o convite `CTS4P-I1-...` (62 caracteres) já vai para a área de transferência; o amigo só cola e entra, sem código de volta. Usa [iroh](https://github.com/n0-computer/iroh): conexão QUIC P2P com *hole punching* e, se os dois estiverem atrás de CGNAT/NAT simétrico, cai sozinho para os relays públicos gratuitos do iroh. Nenhum servidor nosso.
2. **Direto / VPN (Radmin VPN, Tailscale, ZeroTier, Hamachi ou LAN):** conexão TCP direta por `IP:Porta`, sem servidor externo. O CTS4P detecta e rotula automaticamente seus IPs de VPN e rede local com botão de copiar.
3. **P2P manual (sem VPN e sem servidor):** conexão WebRTC P2P com códigos de convite/resposta (`CTS4P-O2-...` / `CTS4P-A2-...`) para colar no Discord/WhatsApp.
4. **Sala `CTS-XXXX` (WebRTC + sinalização, avançado):** código curto via servidor próprio (Cloudflare Worker ou Python); só aparece se `connection_mode` for `signaling` no `config.json`.

Feito sobre o antigo [ts4multiplayer](https://github.com/dptetc/ts4mp) (Python, 2019) e reescrito para a versão atual do jogo (**1.129.39.1030**, 64-bit, DX11, Python 3.7).

> **Estado:** em desenvolvimento ativo (0.5.0). Até a 0.4.x o projeto se chamava *ts4mp*; o instalador migra essa instalação sozinho. Veja a tabela de [Status](#status): algumas partes já foram validadas dentro do jogo, outras ainda não.

---

## Arquitetura

```
 PC do HOST                                               PC do CONVIDADO
 ┌─────────────────────────────────────┐                  ┌─────────────────────────────────────┐
 │ TS4_x64.exe (render/UI, com DRM)     │                  │ TS4_x64.exe                         │
 │   └ IDXGISwapChain::Present ─► overlay ImGui            │   └ overlay ImGui                    │
 │ Simulation_x64.dll (simulação)       │                  │ Simulation_x64.dll (CONGELADA)       │
 │   └ despachante cliente→sim 0x24380 ─► hook de construção (MinHook, AOB + RTTI)               │
 │ Python 3.7 do jogo                   │                  │ Python 3.7 do jogo                   │
 │   └ cts4p.ts4script                  │  GAME_MSG ──────►│   └ omega.send → UI do convidado     │
 │       cliente virtual por convidado  │ ◄────── COMMAND  │     comandos da UI → host            │
 │            ▲ ctypes (anéis SPSC, ~25 µs)                │            ▲ ctypes                  │
 │ winmm.dll  │ (núcleo nativo C++20)   │ ◄═ WebRTC P2P ═► │ winmm.dll  │                        │
 │   sala/sinalização, manifesto, save zstd, replay        │                                      │
 └─────────────────────────────────────┘                  └─────────────────────────────────────┘
                  ▲ só para se encontrarem: servidor de sinalização (Cloudflare Worker / Python)
```

* **`winmm.dll` (proxy):** o jogo a carrega sozinho da pasta `Game\Bin`. Ela repassa as **181 funções** da `winmm.dll` verdadeira do Windows (mesmos ordinais) e só ativa o CTS4P dentro do `TS4_x64.exe`. O `dinput8.dll` não serviria: o jogo não o importa.
* **Host autoritativo + cliente fino:** só o host simula. Tudo que a simulação dele manda à própria UI (necessidades, humor, filas, dinheiro, relógio) é espelhado aos convidados. Cada convidado tem um **cliente virtual** no host, com Sim ativo e seletor próprios. Os comandos da UI do convidado (**287 comandos Live**, gerados a partir do código do jogo) rodam no host como esse cliente, e as respostas pessoais (menu de torta, diálogos) voltam só para ele.
* **Entrada e viagens:** o host pausa, salva num slot dedicado (`Slot_00054d50.save`, sem tocar nos saves do jogador), comprime com zstd e envia. O convidado carrega esse save.
* **Construção:** toda operação de construção chega ao `Simulation_x64.dll` como um quadro `RequestBuildBuyOp` (`0x3a0f613c`). O hook copia o quadro, envia e o outro jogo o reaplica pelo mesmo despachante, na mesma thread. Um **portão** só libera isso com os dois jogos no mesmo lote, e o **Lot State Hash** devolve o lote do host se algo divergir.

Detalhes: [docs/FASE1_RELATORIO.md](docs/FASE1_RELATORIO.md) (engenharia reversa), [docs/FASE3.md](docs/FASE3.md) (sincronização), [docs/FASE4.md](docs/FASE4.md) (construção), [docs/TESTES_NO_JOGO.md](docs/TESTES_NO_JOGO.md) (testes no jogo real e bugs corrigidos).

## Status

Validado em dezembro de 2026 com dois PCs reais, jogo 1.130.60.

| Recurso | Estado |
|---|---|
| Proxy `winmm.dll`, overlay DX11 (INSERT), loopback 127.0.0.1 | ✅ validado no jogo real |
| **Convite rápido (iroh)**: convite de mão única, hole punching QUIC + relay | ✅ testado entre 2 processos pela internet; falta confirmar entre 2 PCs |
| **P2P Direto** sem VPN e sem servidor (códigos de convite/resposta) | ✅ validado entre 2 PCs |
| Códigos P2P curtos (v2, ~230 caracteres em vez de ~680) | ✅ testado entre 2 processos; falta confirmar entre 2 PCs |
| **Conexão Direta** TCP (Radmin/VPN/LAN) | ✅ validado entre 2 PCs (Radmin) |
| Salas com código `CTS-XXXX` pelo servidor de sinalização (TLS verificado) | ✅ validado (jogo real ↔ convidado de teste) |
| Comparação de versão, DLCs e mods entre os jogadores | ✅ validado entre 2 PCs (detecta versão diferente do mod) |
| Envio do save do host (zstd, hash, backup, gravação atômica) | ✅ validado entre 2 PCs |
| **Criar juntos**: cada um cria o seu Sim e envia a família da Biblioteca para os outros | ✅ validado no jogo real (envio e recebimento) |
| Sincronização automática do save quando o host salva | ⚠ implementado, falta testar com 2 jogadores |
| Espelho de gameplay, cliente virtual, comandos do convidado | ✅ validado em um lote com 2 PCs |
| Relógio compartilhado: menus e diálogos não pausam os dois; pausa de cada um rastreada | ⚠ reescrito depois do teste (corrige o host travado em pausa); retestar com 2 PCs |
| Hook do Modo Construção (AOB + validação + RTTI) | ✅ validado no jogo real (1.129 e 1.130) |
| **Construção compartilhada**: paredes, cômodos e objetos | ✅ validado entre 2 PCs, nos dois sentidos |
| Construção recebida enquanto o outro está no Modo Vivo | ⚠ fica na fila e aparece quando ele abre o Modo Construção (aplicar no Modo Vivo derrubava o jogo) |
| Apagar parede, escada, piso, pintura | ⚠ usam a mesma mensagem da construção; falta testar |
| Lot State Hash + correção automática do lote | ⚠ implementado (corrige após 3 diferenças seguidas, no máximo a cada 5 min); falta testar |
| CAS do convidado | ⚠ experimental |
| Ctrl+Z / Ctrl+Y | ❌ usam outra mensagem (`SendBuildBuyEvent`); por ora o Lot State Hash corrige |
| Ghost Cursor 3D | ❌ por ora só coordenadas no painel |
| Carregar o save no convidado sem clicar | ❌ manual: menu principal > Carregar Jogo |

## Instalar (jogadores)

1. Baixe o `cts4p-<versão>.zip` e extraia.
2. Feche o jogo e dê dois cliques em **`instalar.bat`** > **1 (Instalar)**.
   O instalador acha o jogo, faz backup do que substituir, liga os mods de script, move mods multiplayer conflitantes (S4MP) para o backup e cria o `config.json`.
3. Abra o jogo e aperte `INSERT`.

Desinstalar: `instalar.bat` > **2**. Remove só os arquivos do CTS4P e restaura o que tinha sido substituído (inclusive a `winmm.dll` de outro mod).

## Jogar

Abra o painel com `INSERT` > aba **Sala** e escolha o modo de conexão:

* **Convite rápido (recomendado):**
  1. **Host:** entre no lote > **Criar convite**. O convite `CTS4P-I1-...` já fica copiado: cole no Discord/WhatsApp.
  2. **Convidado:** cole o convite > **Entrar** (com o campo vazio, ele usa o que estiver copiado).
  3. O painel mostra **Direto (P2P)** ou **Via relay** (quando os roteadores bloqueiam a conexão direta). O mesmo convite vale para vários amigos enquanto a sala estiver aberta.
* **Direto / VPN (mais simples com Radmin VPN, Tailscale, Hamachi ou LAN):**
  1. **Host:** entre no lote > escolha a porta (padrão `7777`) > **Abrir servidor** > copie seu IP do Radmin/VPN/LAN mostrado no painel.
  2. **Convidado:** cole o `IP:Porta` > **Conectar**.
* **P2P manual (sem VPN e sem servidor):**
  1. **Host:** clique em **Criar convite P2P**, copie o código `CTS4P-O2-...` e mande no Discord/WhatsApp.
  2. **Convidado:** cole o convite, clique em **Gerar resposta**, copie o `CTS4P-A2-...` e mande de volta.
  3. **Host:** cole a resposta e clique em **Confirmar**.
* **Sala `CTS-XXXX` (com servidor de sinalização):**
  1. Publique o Worker gratuito (`cd signaling\cloudflare && npx wrangler login && npx wrangler deploy`) ou rode `python signaling\python\server.py`.
  2. Configure o endereço direto em `INSERT` > **Sala** > **Avançado** > **Servidor de sinalização**.
  3. **Host:** **Criar sala** e passe o `CTS-XXXX`. **Convidado:** digite o código > **Entrar na sala**.

Quando o save do host chegar ao convidado: **Carregar Jogo > "CTS4P - \<host\>"**.

Console (`Ctrl+Shift+C`): `cts4p.host` (cria o convite rápido e copia), `cts4p.join [convite]` (sem convite: usa a área de transferência), `cts4p.leave`, `cts4p.status`, `cts4p.resync`, `cts4p.unpause`.

## Compilar (desenvolvedores)

Requisitos: Windows 10/11 x64, **Visual Studio 2022** (Desenvolvimento para desktop com C++), CMake ≥ 3.25, **Rust estável** (`rustup`, alvo `x86_64-pc-windows-msvc`; compila o módulo iroh em `native/iroh_link`) e **The Sims 4 instalado** (o `.ts4script` é compilado com o Python 3.7 do próprio jogo). Para `-FullTests`, também Python 3 no PATH.

```powershell
.\build_all.bat              # compila (Release x64, /W4 /WX), testa e gera dist\cts4p-<versão>.zip
.\build_all.bat -FullTests   # + rede entre processos (sala, save de 12 MB, replicação de construção), overlay
.\build_all.bat -SkipTests   # só compila e empacota
.\build_all.bat -Install     # instala neste PC usando o próprio instalador do pacote
```

A primeira compilação baixa e compila as dependências via vcpkg (~10 min): MinHook, Dear ImGui, libdatachannel (com patch para verificar TLS no Windows, em `native/ports/`), OpenSSL, zstd e nlohmann-json, todas estáticas, e o CMake chama o `cargo` para compilar `native/iroh_link` (iroh 1.x em Rust, CRT estático) como biblioteca estática. A saída continua sendo uma única `winmm.dll`: o jogador não instala Python, pip nem nada extra.

### Testes

| Teste | O que cobre |
|---|---|
| `test_proxy` | as 181 funções vão para a `winmm.dll` do System32; o mod fica passivo fora do jogo |
| `test_net loopback` | WebRTC completo dentro de um processo (ICE, DTLS, canais, handshake, ping, chat) |
| `test_net signaling` / `host`+`join` | servidor de sinalização; sala real entre 2 processos |
| `test_net p3host`+`p3join` | comparação de mods, save de 12 MB byte a byte, mensagens de gameplay |
| `test_net p4host`+`p4join` | quadro real de construção atravessa a rede; quadros inválidos e portão fechado são recusados |
| `test_build` | o localizador acha o despachante no `Simulation_x64.dll` **real** (AOB único + validação + RTTI) |
| `test_overlay` | janela D3D11: hook do Present, INSERT, ImGui e screenshot |
| `tests/python/test_game_python.py` | roda no **Python 3.7 do jogo** (via `py37host`): ponte `ctypes`, quadros e fragmentação |
| `tests/test_installer.ps1` | instalar / atualizar / desinstalar / restaurar em pastas falsas |
| `tools/check_game_imports.py` | verifica cada import e atributo do jogo usado pelos scripts contra o código descompilado da versão instalada |
| `tests/fake_guest.py` / `fake_host.py` | jogo real ↔ jogador de teste, comandados pelo canal `debug_control` (desligado por padrão) |

## Estrutura

```
native/                 núcleo C++20 (winmm.dll): proxy, hooks, overlay, rede, ponte IPC, save, construção
  src/proxy/            181 encaminhamentos gerados de System32\winmm.dll
  src/hook/             MinHook, scanner AOB, limites de função (.pdata), resolvedor RTTI
  src/build/            observador/replicador do Modo Construção
  src/net/ src/sync/    sessão WebRTC, protocolo, manifesto, save zstd
  src/ui/ src/render/   overlay ImGui e hooks DX11
  tools/py37host/       roda scripts no Python 3.7 do jogo (compilar .pyc, testes)
srcScripts/cts4p/       scripts do jogo (viram cts4p.ts4script)
  sync/                 host, convidado, roteamento, comandos (tabela gerada), save, CAS, Lot State Hash
  vendor/ctypes/        ctypes do CPython 3.7 (o jogo só traz o _ctypes)
signaling/              servidor de sinalização: Cloudflare Worker e alternativa em Python
installer/              instalar.bat / instalar.ps1 / LEIA-ME.txt
tools/                  build_all, gerador da tabela de comandos, verificador de API, engenharia reversa
tests/                  testes de Python, instalador e jogador de teste
docs/                   relatórios de cada fase
```

## Problemas

* **Log:** `Documentos\Electronic Arts\The Sims 4\Mods\cts4p\cts4p_native.log` (inclui os logs do Python).
* **Painel > Diagnóstico:** versões, hooks, scripts carregados e mods detectados.
* **"Scripts Python não conectaram":** os mods de script estão desligados, ou o `cts4p.ts4script` não está em `Mods`.
* **"Assinatura não encontrada" na aba Construção:** o jogo foi atualizado. O resto do mod continua funcionando e a construção se desliga sozinha até uma nova versão do CTS4P.
* **Conexão não abre entre redes diferentes:** NAT restritivo/CGNAT. Configure um servidor TURN em `ice_servers` no `config.json`.

## Licença e créditos

GPL-3.0 (herdada do [ts4multiplayer](https://github.com/dptetc/ts4mp) de 2019, em que o CTS4P se baseia; veja [LICENSE](LICENSE)). O `ctypes` em `srcScripts/cts4p/vendor` é do CPython 3.7.0 (licença PSF). The Sims é marca da Electronic Arts; este projeto não é afiliado à EA. Use só offline e nunca envie saves modificados para a Galeria.
