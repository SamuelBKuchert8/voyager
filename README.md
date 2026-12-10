# VOYAGER-1 — assistente virtual de mesa

> *"Sua voz vai mais longe."*

A **Voyager** é uma assistente de voz de mesa, de código aberto, criada como Trabalho de Conclusão de Curso de Engenharia da Computação na FSG (Caxias do Sul, RS). Ela é feita com duas placas ESP32 e roda apenas com serviços gratuitos.

- **Wake word local:** reconhece “Voyager” na própria placa (microWakeWord + TensorFlow Lite Micro). Nenhum áudio sai do aparelho antes disso.
- **Conversa por voz:** usa o Gemini Live com áudio nativo (voz Kore), e a sua fala é enviada enquanto você ainda está falando.
- **Respostas atualizadas:** pesquisa no Google quando precisa (notícias, jogos, preços, outras cidades).
- **Música por Bluetooth:** aparece no celular como a caixa de som “Voyager”. A música pausa quando ela fala e volta sozinha depois.
- **Tela touch de 2,4":** mostra os estados da assistente (repouso, ouvindo, pensando, falando), o clima com animação e a capa do álbum com controles. Também traz agenda, configurações, Wi-Fi com teclado e diagnóstico.
- **Google Agenda, Tarefas e Gmail:** funcionam por voz através de uma ponte Google Apps Script na sua própria conta. Ações que mudam algo sempre pedem “confirma?” antes.
- **Clima de agora medido de verdade:** vem da estação de aeroporto mais próxima (METAR). A previsão de 16 dias vem da Open-Meteo.

📘 **Guia interativo de montagem:** https://samuelbkuchert8.github.io/voyager-1/site/ (código em [`site/index.html`](site/index.html)).

---

## Por que a Voyager existe: privacidade por projeto

Assistentes comerciais pedem uma troca difícil: um microfone ligado o tempo todo, dentro de casa, falando com servidores que você não controla. A Voyager parte da premissa contrária. **O aparelho só fala com a internet quando você chama, e todo o caminho do seu áudio pode ser lido neste repositório.**

| Princípio | Como foi implementado |
|---|---|
| **Escuta local** | A palavra “Voyager” é reconhecida dentro do ESP32-S3 por uma rede neural de ~380 kB (microWakeWord + TensorFlow Lite Micro). O áudio é analisado em janelas de 30 ms e descartado em seguida: nada é gravado e nada sai pela rede enquanto a palavra não é detectada. |
| **Rede só sob demanda** | A sessão com o Gemini Live é aberta depois do bipe, dura só aquela conversa e é fechada em seguida. |
| **Sem servidor intermediário** | A placa conversa direto com cada serviço por TLS. Não existe um servidor “da Voyager” no meio, nem conta, nem cadastro. |
| **Seus dados na sua conta** | Agenda, Tarefas e Gmail passam por um Apps Script publicado na conta Google de quem usa, protegido por um TOKEN gerado ali mesmo. Ações que criam, apagam ou enviam algo sempre pedem “confirma?”. |
| **Segredos fora do código** | Wi-Fi, chaves de API e URL da ponte ficam em `secrets.h` e `agenda_secret.h`, que nunca entram no Git (veja o `.gitignore`). |
| **Auditável** | Firmware, ponte e modelo da wake word estão abertos. Qualquer pessoa pode conferir o que é enviado e para onde. |

> **Limite honesto.** Depois do “Voyager”, a sua fala vai para o Gemini. A Voyager usa a cota gratuita da API, e nos termos atuais do Google a cota gratuita pode ter o conteúdo usado para melhorar produtos e revisado por pessoas ([termos da Gemini API](https://ai.google.dev/gemini-api/terms)). Por isso: não diga dados sensíveis para ela. Com faturamento ativo (plano pago), o Google não usa o conteúdo para treinar modelos.

## Arquitetura

```mermaid
flowchart LR
  subgraph DEV["Dispositivo (tudo local)"]
    direction LR
    MIC["INMP441<br/>microfone I2S"]
    subgraph S3["ESP32-S3 N16R8 · cérebro"]
      direction TB
      WW["Wake word local<br/>microWakeWord · TFLite Micro"]
      CORE["Gerenciador de conversa<br/>FreeRTOS · PSRAM 8 MB"]
      UI["Interface<br/>clima · agenda · música"]
      WW -->|"'Voyager' detectado"| CORE
      CORE --> UI
    end
    TFT["Tela 2,4&quot; ST7789<br/>+ touch XPT2046"]
    subgraph WR["ESP32-WROOM-32 · som"]
      direction TB
      MIX["Mixer de áudio<br/>voz × música"]
      BT["Bluetooth<br/>A2DP + AVRCP"]
      BT --> MIX
    end
    AMP["MAX98357A<br/>classe D · 3 W"]
    SPK(("Alto-falante<br/>4 Ω"))
    MIC -->|"I2S 16 kHz"| WW
    UI <-->|"SPI 40 MHz"| TFT
    CORE <-->|"UART 921600 baud<br/>voz ↓ · metadados ↑"| MIX
    MIX -->|"I2S"| AMP --> SPK
  end

  PHONE["Celular"] <-->|"música"| BT

  subgraph CLOUD["Internet (só quando necessário, TLS)"]
    direction TB
    GEM["Gemini Live<br/>voz ↔ voz"]
    WX["Open-Meteo + METAR<br/>clima"]
    ART["iTunes · Deezer<br/>capas"]
    GAS["Apps Script<br/>na conta do usuário"]
  end

  CORE ==>|"WebSocket, só após a wake word"| GEM
  CORE -.->|"HTTPS periódico, sem áudio"| WX
  CORE -.->|"HTTPS, sem áudio"| ART
  CORE -.->|"HTTPS + TOKEN"| GAS

  classDef local fill:#eef7f1,stroke:#3e9a6e,color:#16181d
  classDef cloud fill:#eef3fb,stroke:#4f70b8,color:#16181d
  class MIC,TFT,AMP,SPK,WW,CORE,UI,MIX,BT local
  class GEM,WX,ART,GAS cloud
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
