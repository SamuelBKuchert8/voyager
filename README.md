<p align="center">
  <img src="docs/img/banner.png" alt="Voyager" width="100%">
</p>

<h3 align="center">A assistente de voz que só ouve quando você chama.</h3>

<p align="center">
  Assistente de mesa de código aberto com duas placas ESP32.<br>
  Ela reconhece o próprio nome na placa, sem internet, e só depois se conecta.
</p>

<p align="center">
  <a href="https://samuelbkuchert8.github.io/voyager/site/"><b>Site e guia de montagem</b></a> ·
  <a href="docs/hardware.md"><b>Peças</b></a> ·
  <a href="docs/configuracao.md"><b>Configuração</b></a> ·
  <a href="docs/software.md"><b>Arquitetura</b></a>
</p>

<p align="center">
  <img alt="Licença MIT" src="https://img.shields.io/badge/licen%C3%A7a-MIT-8f7cff?style=flat-square">
  <img alt="ESP32-S3 + ESP32-WROOM" src="https://img.shields.io/badge/placas-ESP32--S3%20%2B%20WROOM-160b36?style=flat-square">
  <img alt="PlatformIO" src="https://img.shields.io/badge/PlatformIO-Arduino-160b36?style=flat-square">
  <img alt="Wake word local" src="https://img.shields.io/badge/wake%20word-local%20%C2%B7%2061%20kB-ff6fae?style=flat-square">
  <img alt="Custo mensal R$ 0" src="https://img.shields.io/badge/custo%20mensal-R%24%200-160b36?style=flat-square">
</p>

<p align="center">
  <img src="docs/img/telas.png" alt="Telas reais da Voyager: repouso, ouvindo, clima e música" width="100%">
</p>

## O que ela faz

| Recurso | Como funciona |
|---|---|
| **Wake word local** | Reconhece “Voyager” dentro do ESP32-S3 (microWakeWord + TensorFlow Lite Micro). Nenhum áudio sai do aparelho antes disso. |
| **Conversa por voz** | Gemini Live com áudio nativo. A sua fala vai enquanto você ainda está falando. |
| **Respostas atualizadas** | Pesquisa no Google quando precisa: notícias, jogos, preços, outras cidades. |
| **Música por Bluetooth** | Aparece no celular como a caixa “Voyager”. A música pausa quando ela fala e volta sozinha. |
| **Tela touch de 2,4"** | Repouso, ouvindo, pensando e falando, clima animado, capa do álbum, agenda, Wi-Fi e diagnóstico. |
| **Agenda, Tarefas e Gmail** | Por voz, com uma ponte Google Apps Script na sua própria conta. Ações que mudam algo sempre pedem “confirma?”. |
| **Clima medido de verdade** | Agora: estação de aeroporto mais próxima (METAR). Previsão de 16 dias: Open-Meteo. |

## Sumário

- [Privacidade por projeto](#privacidade-por-projeto)
- [Arquitetura](#arquitetura)
- [Estrutura do repositório](#estrutura-do-repositório)
- [Começar](#começar)
- [Serviços usados](#serviços-usados-todos-gratuitos)
- [Documentação](#documentação)
- [Licença](#licença)

## Privacidade por projeto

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
  MIC["INMP441<br/>microfone I2S"]
  TFT["Tela 2,4 pol. ST7789<br/>touch XPT2046"]

  subgraph S3["ESP32-S3 N16R8 · cérebro"]
    WW["Wake word local<br/>microWakeWord + TFLite Micro"]
    CORE["Gerenciador de conversa<br/>FreeRTOS · PSRAM 8 MB"]
    UI["Interface<br/>clima · agenda · música"]
  end

  subgraph WR["ESP32-WROOM-32 · som"]
    MIX["Mixer de áudio<br/>voz × música"]
    BT["Bluetooth A2DP + AVRCP"]
  end

  AMP["MAX98357A + alto-falante 4 Ω"]
  PHONE["Celular"]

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

### Uma conversa, do silêncio ao “sim”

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
| `site/` | [Guia de montagem interativo](https://samuelbkuchert8.github.io/voyager/site/montagem.html) (GitHub Pages) |
| `docs/` | Documentação: hardware, montagem, software, configuração, problemas |

## Começar

1. Monte o hardware pelo [guia interativo de montagem](https://samuelbkuchert8.github.io/voyager/site/montagem.html).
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

<p align="center">
  <img src="site/img/favicon.svg" width="28" alt=""><br>
  Projeto de TCC de <b>Samuel Bado Kuchert</b> · Engenharia da Computação · FSG, Caxias do Sul · 2026
</p>
