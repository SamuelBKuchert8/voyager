# VOYAGER-1 — assistente virtual de mesa

> *"Sua voz vai mais longe."*

A **Voyager** é uma assistente de voz de mesa, de código aberto, criada como Trabalho de Conclusão de Curso de Engenharia da Computação na FSG (Caxias do Sul, RS). Ela é feita com duas placas ESP32 e roda apenas com serviços gratuitos.

- **Wake word local:** reconhece “Voyager” na própria placa (microWakeWord + TensorFlow Lite Micro). Nenhum áudio sai do aparelho antes disso.
- **Conversa por voz:** usa o Gemini Live com áudio nativo (voz Kore), e a sua fala é enviada enquanto você ainda está falando.
- **Respostas atualizadas:** pesquisa no Google quando precisa (notícias, jogos, preços, outras cidades).
- **Música por Bluetooth:** aparece no celular como a caixa de som “Voyager”. A música pausa quando ela fala e volta sozinha depois.
- **Tela touch de 2,8":** mostra os estados da assistente (repouso, ouvindo, pensando, falando), o clima com animação e a capa do álbum com controles. Também traz agenda, configurações, Wi-Fi com teclado e diagnóstico.
- **Google Agenda, Tarefas e Gmail:** funcionam por voz através de uma ponte Google Apps Script na sua própria conta. Ações que mudam algo sempre pedem “confirma?” antes.
- **Clima de agora medido de verdade:** vem da estação de aeroporto mais próxima (METAR). A previsão de 16 dias vem da Open-Meteo.

📘 **Guia interativo de montagem:** https://samuelbkuchert8.github.io/voyager-1/site/ (código em [`site/index.html`](site/index.html)).

---

## Arquitetura

```
 INMP441 ──I2S──► ESP32-S3 N16R8 ("cérebro") ◄──SPI──► Tela 2,8" ST7789 + touch XPT2046
                    │  wake word local (microWakeWord)
                    │  Gemini Live (WebSocket TLS), Open-Meteo, METAR, iTunes/Deezer (capas)
                    │  ponte Google Apps Script (Agenda, Tarefas, Gmail)
                    │
                  UART 921600 baud (voz em streaming ↓, dados da música ↑)
                    │
                 ESP32-WROOM-32 ("som") ──I2S──► MAX98357A ──► alto-falante
                    │
                 Bluetooth A2DP/AVRCP ◄──► celular (música)
```

Detalhes em [`docs/software.md`](docs/software.md).

## Estrutura do repositório

| Pasta | Conteúdo |
|---|---|
| `firmware/s3/` | Projeto PlatformIO do ESP32-S3 (assistente, tela, wake word) |
| `firmware/wroom/` | Projeto PlatformIO do ESP32-WROOM (áudio e Bluetooth) |
| `ponte_agenda/` | Script do Google Apps Script (Agenda, Tarefas, Gmail) |
| `site/` | Guia de montagem interativo (uma página HTML, pronta para o GitHub Pages) |
| `docs/` | Documentação: hardware, montagem, software, configuração, problemas |

## Começo rápido

1. Monte o hardware seguindo o [guia de montagem](docs/montagem.md) ou o [site interativo](site/index.html).
2. Instale o **VS Code** e a extensão **PlatformIO**.
3. Em `firmware/s3/include/`, copie `secrets.example.h` para `secrets.h` e preencha o Wi-Fi e as chaves (o passo a passo está em [`docs/configuracao.md`](docs/configuracao.md)).
4. Grave primeiro o `firmware/wroom` e depois o `firmware/s3`.
5. Diga **“Voyager”**.

## Serviços usados (todos gratuitos)

| Serviço | Para quê |
|---|---|
| Google AI Studio — Gemini Live `gemini-2.5-flash-native-audio-preview` | Entender a voz e responder em voz; Pesquisa Google |
| Groq — Whisper large v3 turbo | Reserva de transcrição quando o Live falha |
| Open-Meteo | Previsão do tempo (16 dias) e busca de cidades |
| aviationweather.gov (METAR) | Tempo “agora” medido na estação mais próxima |
| iTunes Search, Deezer, MusicBrainz/Cover Art Archive | Capa do álbum e duração da música |
| Google Apps Script | Ponte para Agenda, Tarefas e Gmail na conta do usuário |
| NTP | Hora certa |

## Documentação

- [Hardware e peças](docs/hardware.md)
- [Montagem e pinagem](docs/montagem.md)
- [Software: arquitetura, tarefas e protocolo entre as placas](docs/software.md)
- [Configuração: chaves, Wi-Fi e ponte Google](docs/configuracao.md)
- [Wake word “Voyager”: como o modelo foi treinado](docs/wake-word.md)
- [Problemas comuns](docs/problemas.md)

## Licença

Código aberto sob a licença MIT ([`LICENSE`](LICENSE)). Os modelos e serviços de terceiros seguem as próprias licenças e termos de uso.

---

Projeto de TCC de **Samuel Bado Kuchert**, Engenharia da Computação, FSG, 2026.
