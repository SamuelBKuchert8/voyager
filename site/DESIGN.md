# Voyager · DESIGN.md

Padrão visual "Eco" da Voyager. Vale para as telas da placa (TFT 320×240 deitada) e para o site. Antes de criar uma tela ou seção nova, siga este arquivo.

## Ideia

Céu escuro com luz suave e uma esfera de vidro colorida no centro. Cada estado da assistente muda só o anel de néon em volta da esfera. Tudo o mais fica igual.

## Cores

| Papel | Valor |
|---|---|
| Fundo | `#020103` |
| Luz violeta (atrás da esfera) | `rgb(80,55,170)` a 30% |
| Luz azul (canto) | `rgb(40,70,200)` a 13% |
| Luz magenta (canto) | `rgb(160,60,150)` a 11% |
| Texto principal | `#F3EEFB` |
| Texto secundário | `#CFC7E8` |
| Texto de apoio | `#B3AACF` |
| Borda de vidro | `rgba(201,192,230,.18)` |
| Superfície de vidro | `rgba(255,255,255,.045)` a `.05` |
| Seleção, foco e destaque | `#D24BFF` / `#7B4DFF` |

### Anel por estado

| Estado | Cores do anel (cônico) |
|---|---|
| Ouvindo | `#3D5BFF` `#7B4DFF` `#D24BFF` `#FF5FD0` |
| Pensando | `#3050FF` `#C040FF` `#FF3060` `#50C8FF` + dois arcos girando |
| Falando | `#FF7A2A` `#FF4F8A` `#FFC24A` `#FF5A3C` |

### Esfera

Gradiente de horizonte, de cima para baixo: `#020008` → `#05061a` → `#0b1f6a` → `#1f5fe0` → `#8fbff2` → `#d6b8f0` → `#ffd2dc`. Por cima vão manchas de luz (reflexo branco, azul, magenta e pêssego), tudo desfocado em 7 px. O granulado fica por cima de tudo, com alfa 14.

## Site: uma viagem por bordas de luz

Cada seção nasce de uma borda de luz, como na tela inicial da placa: borda de planeta, órbita ou anel.

| Seção | Cena | Paleta |
|---|---|---|
| Topo | Borda de planeta com uma estrela nascendo, estrelas e granulado (canvas) | First Light |
| Conversa | A esfera real da placa; o fundo segue o estado | Ultra Silk (ouvindo), First Light (pensando), Flashover (falando) |
| Clima | A tela inicial em cada hora do dia, com o sol correndo pela órbita | First Light, Under Glow e Ultra Silk, conforme a hora e o tempo |
| Música | Faixa de luz iridescente atrás da tela | Hot Oil |
| Agenda | Planeta lilás nascendo embaixo | Under Glow |
| Voy | Céu em pixels | Roxo do Voy (#9C84F5, #5434BF) |
| Ajustes | Brilho violeta embaixo | Ultra Silk |
| Fim | Anel do Saturno do logo desenhado pela rolagem | Under Glow |

## Movimento e páginas

- Em telas grandes, o site anda uma página por vez: cada seção tem exatamente a altura da janela, e a roda do mouse, o touchpad (um gesto = uma página) e as teclas Page Down, setas e espaço levam sempre a uma página inteira. No celular a rolagem é normal.
- Ordem das páginas: topo, conversa, clima (prévia), clima (previsão), música, agenda, Voy, ajustes, por dentro, fim.
- GSAP + ScrollTrigger para a abertura do topo, os títulos palavra por palavra e os efeitos ligados à rolagem.
- Conversa: a esfera troca sozinha entre ouvindo, pensando e falando; tocar num estado fixa nele.
- Clima: prévia por cenas com horários fixos (05:40, 07:10, 12:30, 15:20, 16:40, 17:30, 19:45, 21:10, 23:20), cerca de 4 s cada, com transição suave na própria tela Eco.
- Curvas de saída suaves (cubic-bezier(.23,1,.32,1)); efeitos de passar o mouse só com mouse.
- Com movimento reduzido, tudo aparece pronto e parado.

## Tipografia

- Títulos e números: Space Grotesk 500/600, espaçamento −0.025em, altura de linha 1.05, `text-wrap: balance`.
- Texto corrido: Inter, 16 a 19 px, até uns 60 caracteres por linha.
- Rótulo de estado na tela: Sora 300, caixa alta, espaçamento .22em a .32em (OUVINDO, PENSANDO, FALANDO).
- Hora e números que mudam usam algarismos tabulares.

## Componentes

- **Tela da placa (`.dev`):** moldura escura arredondada (22 px) com a imagem 4:3 e brilho na cor do estado.
- **Cartão de vidro:** superfície e borda de vidro, raio 20 a 24 px.
- **Botão principal:** pílula `#F3EEFB` com texto escuro e brilho violeta. O secundário é de vidro.
- **Seletor (`.seg`):** pílulas. A pílula ativa fica clara.

## Regras

- Alvos de toque com pelo menos 44 px.
- Foco visível em tudo, com anel `#D24BFF`.
- Com `prefers-reduced-motion`, nada se move.
- Sem rótulo pequeno em cima dos títulos, sem texto em gradiente e sem emoji no lugar de ícone (ícones em SVG de traço).
- As imagens das telas são capturas reais da placa, com dados de exemplo.
