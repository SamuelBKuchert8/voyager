# Configuração

## 1. Chaves (todas gratuitas)

| Chave | Onde criar |
|---|---|
| `GEMINI_API_KEY` | [aistudio.google.com](https://aistudio.google.com) → *Get API key*. Plano gratuito, sem cobrança ativada |
| `GROQ_API_KEY` | [console.groq.com](https://console.groq.com) → *API Keys* (reserva de transcrição) |

## 2. `secrets.h`

Em `firmware/s3/include/`, copie `secrets.example.h` para `secrets.h` e preencha:

```cpp
#define WIFI_SSID      "nome-da-sua-rede"
#define WIFI_PASSWORD  "senha-da-rede"
#define GEMINI_API_KEY "sua-chave-do-ai-studio"
#define GROQ_API_KEY   "sua-chave-do-groq"
```

O `secrets.h` está no `.gitignore` e **nunca** vai para o GitHub. Outras redes Wi-Fi podem ser adicionadas pela própria tela (ícone do Wi-Fi). Elas ficam salvas na memória da placa.

## 3. Cidade, volumes e tema

Todos são escolhidos na tela **Configurações** (engrenagem) e salvos na memória (NVS). A cidade é procurada na geocodificação da Open-Meteo.

## 4. Ponte Google Agenda, Tarefas e Gmail (opcional)

1. Em [script.google.com](https://script.google.com), crie um projeto e cole o conteúdo de `ponte_agenda/voyager_ponte.gs`.
2. Em **Configurações do projeto → Propriedades do script**, crie a propriedade `TOKEN` com uma senha longa e aleatória.
3. Em **Serviços**, adicione **Google Calendar API** (para o link do Meet) e **Tasks API**.
4. Clique em **Implantar → Nova implantação → App da Web**, executando como “Eu”, com acesso para “Qualquer pessoa”. Autorize.
5. Em `firmware/s3/include/`, copie `agenda_secret.example.h` para `agenda_secret.h` e coloque a URL:

```cpp
#define AGENDA_URL "https://script.google.com/macros/s/XXXX/exec?token=SUA_SENHA"
```

Sem `agenda_secret.h`, o firmware compila sem as funções de agenda e e-mail.

**Segurança:** a ponte só responde com o `TOKEN` certo. Criar, editar, apagar, enviar ou responder sempre passam por uma prévia, e a assistente pergunta “confirma?” antes de fazer.

## 5. Logs

| Constante | Arquivo | Efeito |
|---|---|---|
| `LOG_DETALHADO` | `src/main.cpp` | `1` mostra tempos, clima e mensagens do Live |
| `LOG_TELA` | `src/display.cpp` | `1` mostra tempos de quadro e toques |
| `LOG_DET` | firmware do WROOM | `1` mostra metadados e comandos |
