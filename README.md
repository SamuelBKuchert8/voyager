# VOYAGER-1 — assistente virtual de mesa

> **Uma assistente de voz que não escuta você.**

A **Voyager** é uma assistente de voz de mesa, de código aberto, criada como Trabalho de Conclusão de Curso de Engenharia da Computação na FSG (Caxias do Sul, RS). A tese do trabalho: dá para ter uma assistente útil, com voz natural, música e agenda, **sem deixar um microfone da casa ligado à internet**. Ela só se conecta quando ouve o próprio nome, e cada passo desse caminho pode ser conferido neste repositório. Roda em duas placas ESP32 e usa apenas serviços gratuitos.

- **Wake word local:** reconhece “Voyager” na própria placa (microWakeWord + TensorFlow Lite Micro). Nenhum áudio sai do aparelho antes disso.
- **Conversa por voz:** usa o Gemini Live com áudio nativo (voz Kore), e a sua fala é enviada enquanto você ainda está falando.
- **Respostas atualizadas:** pesquisa no Google quando precisa (notícias, jogos, preços, outras cidades).
- **Música por Bluetooth:** aparece no celular como a caixa de som “Voyager”. A música pausa quando ela fala e volta sozinha depois.
- **Tela touch de 2,4":** mostra os estados da assistente (repouso, ouvindo, pensando, falando), o clima com animação e a capa do álbum com controles. Também traz agenda, configurações, Wi-Fi com teclado e diagnóstico.
- **Google Agenda, Tarefas e Gmail:** funcionam por voz através de uma ponte Google Apps Script na sua própria conta. Ações que mudam algo sempre pedem “confirma?” antes.
- **Clima de agora medido de verdade:** vem da estação de aeroporto mais próxima (METAR). A previsão de 16 dias vem da Open-Meteo.

### 🔧 [Abrir o guia interativo de montagem →](https://samuelbkuchert8.github.io/voyager-1/site/)

---

## Por que a Voyager existe: privacidade por projeto

Assistentes comerciais pedem uma troca difícil: um microfone ligado o tempo todo, dentro de casa, falando com servidores que você não controla. A Voyager parte da premissa contrária. **O aparelho só fala com a internet quando você chama, e todo o caminho do seu áudio pode ser lido neste repositório.**

| Princípio | Como foi implementado |
|---|---|
| **Escuta local** | A palavra “Voyager” é reconhecida dentro do ESP32-S3 por uma rede neural de 61 kB (microWakeWord + TensorFlow Lite Micro). O áudio é analisado em janelas de 30 ms e descartado em seguida: nada é gravado e nada sai pela rede enquanto a palavra não é detectada. |
| **Rede só sob demanda** | A conexão com o Gemini Live (`live_pre_start`) só é chamada depois da detecção, dura aquela conversa e é fechada em seguida. No Monitor Serial, as linhas `[WAKE]` sempre vêm antes de qualquer `[Live]`. Quando a própria Voyager faz uma pergunta, ela espera a resposta por alguns segundos sem pedir o nome de novo. |
| **Sem servidor intermediário** | A placa conversa direto com cada serviço por TLS. Não existe um servidor “da Voyager” no meio, nem conta, nem cadastro. |
| **Seus dados na sua conta** | Agenda, Tarefas e Gmail passam por um Apps Script publicado na conta Google de quem usa, protegido por um TOKEN gerado ali mesmo. Ações que criam, apagam ou enviam algo sempre pedem “confirma?”. |
| **Segredos fora do código** | Wi-Fi, chaves de API e URL da ponte ficam em `secrets.h` e `agenda_secret.h`, que nunca entram no Git (veja o `.gitignore`). |
| **Auditável** | Firmware, ponte e modelo da wake word estão abertos. Qualquer pessoa pode conferir o que é enviado e para onde. |

> **Limite honesto.** Depois do “Voyager”, a sua fala vai para o Gemini. A Voyager usa a cota gratuita da API, e nos termos atuais do Google a cota gratuita pode ter o conteúdo usado para melhorar produtos e revisado por pessoas ([termos da Gemini API](https://ai.google.dev/gemini-api/terms)). Por isso: não diga dados sensíveis para ela. Com faturamento ativo (plano pago), o Google não usa o conteúdo para treinar modelos.

## Arquitetura

```mermaid
flowchart TB
  MIC["🎙️ INMP441<br/>microfone I2S"]
  TFT["🖥️ Tela 2,4 pol. ST7789<br/>touch XPT2046"]

  subgraph S3["ESP32-S3 N16R8 · cérebro"]
    WW["Wake word local<br/>microWakeWord + TFLite Micro"]
    CORE["Gerenciador de conversa<br/>FreeRTOS · PSRAM 8 MB"]
    UI["Interface<br/>clima · agenda · música"]
  end

  subgraph WR["ESP32-WROOM-32 · som"]
    MIX["Mixer de áudio<br/>voz × música"]
    BT["Bluetooth A2DP + AVRCP"]
  end

  AMP["🔊 MAX98357A + alto-falante 4 Ω"]
  PHONE["📱 Celular"]

  subgraph CLOUD["Internet · TLS · só quando necessário"]
    GEM["Gemini Live<br/>voz ↔ voz"]
    WX["Open-Meteo + METAR"]
    ART["iTunes · Deezer<br/>capas"]
    GAS["Apps Script<br/>na conta do usuário"]
  end

  MIC -->|"I2S 16 kHz · nunca sai do aparelho"| WW
  WW -->|"'Voyager' detectado"| CORE
  CORE --> UI
  UI <-->|"SPI 40 MHz"| TFT
  CORE <-->|"UART 921600 baud"| MIX
  BT --> MIX
  MIX -->|"I2S"| AMP
  PHONE <-->|"música"| BT

  CORE ==>|"WebSocket, só após a wake word"| GEM
  CORE -.->|"sem áudio"| WX
  CORE -.->|"sem áudio"| ART
  CORE -.->|"TOKEN"| GAS
```

### Caminho de uma pergunta

```mermaid
sequenceDiagram
  autonumber
  actor U as Você
  participant M as INMP441
  participant S as ESP32-S3
  participant G as Gemini Live
  participant W as ESP32-WROOM
  U->>M: fala qualquer coisa
  M->>S: áudio I2S (analisado e descartado)
  Note over S: nada sai do aparelho
  U->>M: "Voyager"
  S->>S: wake word confirmada (pico ≥ 0,80)
  S->>W: BEEP (UART)
  S->>G: abre WebSocket TLS e envia a voz em streaming
  Note over S: fim da fala = 0,65 s de silêncio
  G-->>S: resposta em áudio (streaming)
  S->>W: áudio da resposta (UART 921600)
  W->>U: toca no alto-falante (música pausa e volta sozinha)
  S-xG: sessão encerrada
```

Detalhes em [`docs/software.md`](docs/software.md).

## Estrutura do repositório

| Pasta | Conteúdo |
|---|---|
| `firmware/s3/` | Projeto PlatformIO do ESP32-S3 (assistente, tela, wake word) |
| `firmware/wroom/` | Projeto PlatformIO do ESP32-WROOM (áudio e Bluetooth) |
| `ponte_agenda/` | Script do Google Apps Script (Agenda, Tarefas, Gmail) |
| `site/` | [Guia de montagem interativo](https://samuelbkuchert8.github.io/voyager-1/site/) (GitHub Pages) |
| `docs/` | Documentação: hardware, montagem, software, configuração, problemas |

## Começo rápido

1. Monte o hardware pelo [guia interativo de montagem](https://samuelbkuchert8.github.io/voyager-1/site/).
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
