/**
 * Voyager — ponte para o Google Agenda e o Gmail (Google Apps Script).
 * A placa (ESP32-S3) chama este script pela internet com uma chave secreta; o script lê/cria na sua conta
 * e devolve um texto curto que a Voyager fala.
 *
 * Ações (parâmetro "acao"):
 *   teste                                  -> confere se a ponte está funcionando
 *   lista                               -> compromissos de hoje até o fim do mês, para a tela (cards)
 *   agenda  inicio=AAAA-MM-DD  dias=1..14  -> compromissos do período (todas as agendas visíveis)
 *   criar   titulo, data=AAAA-MM-DD, hora=HH:MM (opcional, sem hora = dia todo), dur=minutos (padrão 60),
 *           convidados=e-mails separados por vírgula (opcional: o Google manda o convite para o celular deles),
 *           local=texto (opcional)
 *           meet=1 (opcional: cria link do Google Meet; precisa do serviço avançado Google Calendar API)
 *   excluir titulo, data=AAAA-MM-DD, hora=HH:MM (opcional), quantos=um|todos (opcional), previa=1 (só mostra)
 *   editar  titulo, data, hora (acham) + novo_titulo, nova_data, nova_hora, nova_dur (mudam), previa=1 (só mostra)
 *   tarefa_criar titulo, data (opcional) | tarefas | tarefa_concluir titulo   (precisam do serviço Tasks API)
 *   enviar  para=e-mail, assunto, texto, previa=1 (só mostra)
 *   responder busca, texto, previa=1 (só mostra)
 *   contato nome=texto                     -> acha o e-mail de uma pessoa (lista CONTATOS abaixo ou e-mails trocados)
 *   emails                                 -> e-mails não lidos da caixa de entrada (até 8)
 *   ler     busca=texto                    -> o e-mail mais recente que bate com a busca (remetente ou assunto)
 *
 * Enviar/responder/apagar/editar: a placa só chama sem previa depois do "sim" do usuário.
 */

const MAX_EVENTOS = 15;

// Apelidos que você fala para a Voyager -> e-mail. Preencha com quem você costuma marcar reunião.
// Quem não estiver aqui é procurado nos seus e-mails (remetentes/destinatários com esse nome).
const CONTATOS = {
  // 'tainer': 'email.do.professor@fsg.edu.br',
  // 'orientador': 'email.do.orientador@fsg.edu.br',
};

function doGet(e) {
  const p = (e && e.parameter) || {};
  const chave = PropertiesService.getScriptProperties().getProperty('TOKEN');
  if (!chave || p.token !== chave) return texto('ERRO: chave inválida.');
  try {
    switch (p.acao) {
      case 'teste':  return texto('OK, ponte funcionando. Agendas visíveis: ' + agendas().length + '.');
      case 'agenda': return texto(agenda(p.inicio, parseInt(p.dias, 10) || 1));
      case 'lista':  return texto(listaTela());
      case 'criar':  return texto(criar(p));
      case 'excluir': return texto(excluir(p));
      case 'editar':  return texto(editar(p));
      case 'tarefa_criar': return texto(tarefaCriar(p));
      case 'tarefas': return texto(tarefasListar());
      case 'tarefa_concluir': return texto(tarefaConcluir(p));
      case 'enviar':  return texto(enviar(p));
      case 'responder': return texto(responder(p));
      case 'emails': return texto(emails());
      case 'ler':    return texto(ler(p.busca || ''));
      case 'contato': return texto(contato(p.nome || ''));
    }
    return texto('ERRO: ação desconhecida.');
  } catch (err) {
    return texto('ERRO: ' + err.message);
  }
}

// Rode esta função UMA vez no editor (botão Executar) para criar a chave secreta.
// A chave aparece no "Registro de execução": copie para o secrets.h da placa.
function gerarChave() {
  const chave = Utilities.getUuid().replace(/-/g, '') + Utilities.getUuid().replace(/-/g, '').slice(0, 8);
  PropertiesService.getScriptProperties().setProperty('TOKEN', chave);
  Logger.log('Chave da Voyager (copie para o secrets.h): ' + chave);
}

// ------------------------------------------------------------------------------------------------
function texto(t) {
  return ContentService.createTextOutput(t).setMimeType(ContentService.MimeType.TEXT);
}
function fuso() { return Session.getScriptTimeZone(); }
function fmt(d, f) { return Utilities.formatDate(d, fuso(), f); }
function diaDe(s) {                       // "2026-12-05" -> 05/12/2026 00:00 no fuso do projeto
  if (!s || !/^\d{4}-\d{2}-\d{2}$/.test(s)) return hojeZero();
  return Utilities.parseDate(s + ' 00:00', fuso(), 'yyyy-MM-dd HH:mm');
}
function hojeZero() { return Utilities.parseDate(fmt(new Date(), 'yyyy-MM-dd') + ' 00:00', fuso(), 'yyyy-MM-dd HH:mm'); }
const SEMANA = ['dom', 'seg', 'ter', 'qua', 'qui', 'sex', 'sáb'];
function diaCurto(d) { return SEMANA[parseInt(fmt(d, 'u'), 10) % 7] + ' ' + fmt(d, 'dd/MM'); }
function agendas() { return CalendarApp.getAllCalendars().filter(function (c) { return !c.isHidden(); }); }

// ---------------------------------------- AGENDA ------------------------------------------------
function agenda(inicio, dias) {
  dias = Math.max(1, Math.min(14, dias));
  const ini = diaDe(inicio);
  const fim = new Date(ini.getTime() + dias * 86400000);
  let lista = [];
  agendas().forEach(function (cal) {
    cal.getEvents(ini, fim).forEach(function (ev) { lista.push({ ev: ev, cal: cal.getName() }); });
  });
  lista.sort(function (a, b) { return a.ev.getStartTime() - b.ev.getStartTime(); });
  const per = dias === 1 ? diaCurto(ini) : diaCurto(ini) + ' a ' + diaCurto(new Date(fim.getTime() - 1));
  if (!lista.length) return 'Nenhum compromisso (' + per + ').';
  const linhas = lista.slice(0, MAX_EVENTOS).map(function (x) {
    const ev = x.ev;
    const quando = ev.isAllDayEvent()
      ? diaCurto(ev.getStartTime()) + ' dia todo'
      : diaCurto(ev.getStartTime()) + ' ' + fmt(ev.getStartTime(), 'HH:mm') + '-' + fmt(ev.getEndTime(), 'HH:mm');
    const onde = ev.getLocation() ? ' em ' + ev.getLocation().split(',')[0] : '';
    return quando + ' ' + ev.getTitle() + onde;
  });
  let t = lista.length + ' compromisso(s) (' + per + '; agora ' + fmt(new Date(), 'dd/MM HH:mm') + '):\n' + linhas.join('\n');
  if (lista.length > MAX_EVENTOS) t += '\n... e mais ' + (lista.length - MAX_EVENTOS) + '.';
  return t;
}

// Lista para a TELA do Voyager (cards): de hoje até o fim do mês (se faltar menos de 7 dias, até o fim do
// mês seguinte). Até 60 compromissos, uma linha cada:  AAAAMMDD|HHMM|HHMM|diaTodo(0/1)|meet(0/1)|título
const MAX_TELA = 60;
function listaTela() {
  const ini = hojeZero();
  const y = parseInt(fmt(ini, 'yyyy'), 10), m = parseInt(fmt(ini, 'MM'), 10), d = parseInt(fmt(ini, 'dd'), 10);
  const ultimo = new Date(y, m, 0).getDate();               // último dia do mês
  const meses = (ultimo - d < 7) ? 2 : 1;
  const fim = Utilities.parseDate(Utilities.formatString('%04d-%02d-01 00:00', m + meses > 12 ? y + 1 : y,
                                  ((m + meses - 1) % 12) + 1), fuso(), 'yyyy-MM-dd HH:mm');
  let lista = [];
  agendas().forEach(function (cal) {
    let feito = false;
    try {                                                   // API avançada: traz o link do Meet
      let tok;
      do {
        const r = Calendar.Events.list(cal.getId(), { timeMin: ini.toISOString(), timeMax: fim.toISOString(),
                  singleEvents: true, orderBy: 'startTime', maxResults: 100, pageToken: tok });
        (r.items || []).forEach(function (e) {
          if (e.status === 'cancelled') return;
          const dia = !!(e.start && e.start.date);
          const a = dia ? Utilities.parseDate(e.start.date + ' 00:00', fuso(), 'yyyy-MM-dd HH:mm') : new Date(e.start.dateTime);
          const b = dia ? a : new Date(e.end.dateTime);
          lista.push({ a: a, b: b, dia: dia, meet: !!e.hangoutLink, t: e.summary || '(sem título)' });
        });
        tok = r.nextPageToken;
      } while (tok && lista.length < 200);
      feito = true;
    } catch (err) { }
    if (!feito) cal.getEvents(ini, fim).forEach(function (ev) {
      lista.push({ a: ev.getStartTime(), b: ev.getEndTime(), dia: ev.isAllDayEvent(), meet: false, t: ev.getTitle() });
    });
  });
  lista.sort(function (p, q) { return p.a - q.a; });
  const linhas = lista.slice(0, MAX_TELA).map(function (x) {
    const t = String(x.t).replace(/[|\r\n]+/g, ' ').trim().substring(0, 60);
    return fmt(x.a, 'yyyyMMdd') + '|' + (x.dia ? '0000' : fmt(x.a, 'HHmm')) + '|' + (x.dia ? '0000' : fmt(x.b, 'HHmm')) +
           '|' + (x.dia ? 1 : 0) + '|' + (x.meet ? 1 : 0) + '|' + t;
  });
  return 'LISTA ' + lista.length + '\n' + linhas.join('\n');
}

function criar(p) {
  const titulo = (p.titulo || '').trim();
  if (!titulo) return 'ERRO: falta o título.';
  if (!/^\d{4}-\d{2}-\d{2}$/.test(p.data || '')) return 'ERRO: data inválida (use AAAA-MM-DD).';
  const cal = CalendarApp.getDefaultCalendar();
  const conv = String(p.convidados || '').split(',').map(function (x) { return x.trim(); }).filter(String);
  for (let i = 0; i < conv.length; i++)
    if (!/^[^@\s]+@[^@\s]+\.[^@\s]+$/.test(conv[i])) return 'ERRO: convidado sem e-mail válido (' + conv[i] + '). Use a ação contato antes.';
  const quem = conv.length ? ' Convite enviado para ' + conv.join(', ') + '.' : '';
  const temHora = p.hora && /^\d{1,2}:\d{2}$/.test(p.hora);
  const ini = temHora ? Utilities.parseDate(p.data + ' ' + p.hora, fuso(), 'yyyy-MM-dd HH:mm') : diaDe(p.data);
  const dur = Math.max(5, Math.min(24 * 60, parseInt(p.dur, 10) || 60));
  const fim = new Date(ini.getTime() + (temHora ? dur * 60000 : 86400000));
  const igual = cal.getEvents(ini, fim).filter(function (ev) {      // não duplica (mesmo título no mesmo horário)
    return ev.getTitle().toLowerCase() === titulo.toLowerCase() && ev.getStartTime().getTime() === ini.getTime();
  });
  if (igual.length) return 'Já existia: ' + titulo + ', ' + diaCurto(ini) + (temHora ? ' às ' + fmt(ini, 'HH:mm') : '') + '. Nada foi criado de novo.';
  const quando = temHora ? diaCurto(ini) + ' das ' + fmt(ini, 'HH:mm') + ' às ' + fmt(fim, 'HH:mm') : diaCurto(ini) + ' (dia todo)';

  if (p.meet === '1' || p.meet === 'true') {         // reunião online: precisa do serviço avançado "Google Calendar API"
    if (typeof Calendar === 'undefined') return 'ERRO: para criar link do Meet, ative no script: Serviços (+) > Google Calendar API.';
    const ev = { summary: titulo, location: p.local || undefined,
                 attendees: conv.map(function (e) { return { email: e }; }),
                 conferenceData: { createRequest: { requestId: Utilities.getUuid(), conferenceSolutionKey: { type: 'hangoutsMeet' } } } };
    if (temHora) { ev.start = { dateTime: ini.toISOString(), timeZone: fuso() }; ev.end = { dateTime: fim.toISOString(), timeZone: fuso() }; }
    else { ev.start = { date: fmt(ini, 'yyyy-MM-dd') }; ev.end = { date: fmt(fim, 'yyyy-MM-dd') }; }
    const r = Calendar.Events.insert(ev, 'primary', { conferenceDataVersion: 1, sendUpdates: conv.length ? 'all' : 'none' });
    return 'Criado: ' + titulo + ', ' + quando + ', com link do Meet (está no convite e na agenda).' + quem;
  }
  const opc = {};
  if (conv.length) { opc.guests = conv.join(','); opc.sendInvites = true; }   // o Google manda o convite por e-mail
  if (p.local) opc.location = p.local;
  if (temHora) cal.createEvent(titulo, ini, fim, opc); else cal.createAllDayEvent(titulo, ini, opc);
  return 'Criado: ' + titulo + ', ' + quando + '.' + quem;
}

// Compara títulos sem ligar para maiúsculas, acentos e pontuação: todas as palavras da busca precisam aparecer.
// ("prova de programacao modelagem web" acha "Prova de Programação, Modelagem Web")
function norm(s) {
  return String(s).toLowerCase().normalize('NFD').replace(/[\u0300-\u036f]/g, '')
    .replace(/[^a-z0-9 ]+/g, ' ').replace(/\s+/g, ' ').trim();
}
// Nota de 0 a 1: quantas palavras da busca aparecem no título. Aceita a partir de 0,6 para aguentar erro da fala
// ("programação modal web" acha "Programação Modelagem Web": 2 de 3 palavras).
function nota(titulo, busca) {
  const t = ' ' + norm(titulo) + ' ';
  const ws = norm(busca).split(' ').filter(function (w) { return w && !/^(de|do|da|e|o|a|para|pra|com)$/.test(w); });
  if (!ws.length) return 0;
  let ok = 0;
  ws.forEach(function (w) { if (t.indexOf(w) >= 0 || (w.length >= 5 && t.indexOf(w.substring(0, 4)) >= 0)) ok++; });
  return ok / ws.length;
}
function bate(titulo, busca) { return nota(titulo, busca) >= 0.6; }

// Acha compromissos das SUAS agendas por (parte do) título. Com data: naquele dia; sem data: de hoje até 30 dias.
// A hora só desempata: se nenhum bate com a hora dita (a IA às vezes manda a hora antiga), vale o título.
function acharEventos(p) {
  const titulo = String(p.titulo || '').trim().toLowerCase();
  if (!titulo) return { erro: 'ERRO: falta o título.' };
  const temData = /^\d{4}-\d{2}-\d{2}$/.test(p.data || '');
  const ini = temData ? diaDe(p.data) : hojeZero(), fim = new Date(ini.getTime() + (temData ? 1 : 31) * 86400000);
  // "o compromisso de hoje", "meu evento": título genérico vale qualquer um; e se nada bater pelo nome mas o dia
  // tiver um compromisso só, é ele.
  const generico = /^(o |a |meu |minha )?(compromisso|evento|agenda|marcacao|horario|coisa)s?( de hoje| de amanha)?$/.test(norm(titulo));
  let achados = [], todos = [];
  agendas().filter(function (c) { return c.isOwnedByMe(); }).forEach(function (cal) {
    cal.getEvents(ini, fim).forEach(function (ev) { todos.push(ev); if (generico || bate(ev.getTitle(), titulo)) achados.push(ev); });
  });
  if (!achados.length && temData && todos.length === 1) achados = todos;
  if (!generico && achados.length > 1) {         // vários parecidos: fica com os de nota maior
    const melhor = Math.max.apply(null, achados.map(function (ev) { return nota(ev.getTitle(), titulo); }));
    achados = achados.filter(function (ev) { return nota(ev.getTitle(), titulo) === melhor; });
  }
  achados.sort(function (x, y) { return x.getStartTime() - y.getStartTime(); });
  if (p.hora && /^\d{1,2}:\d{2}$/.test(p.hora)) {
    const naHora = achados.filter(function (ev) { return !ev.isAllDayEvent() && fmt(ev.getStartTime(), 'H:mm') === p.hora.replace(/^0/, ''); });
    if (naHora.length) achados = naHora;
  }
  if (!temData && achados.length > 1) {        // sem data: fica com o dia do primeiro encontrado
    const d0 = fmt(achados[0].getStartTime(), 'yyyyMMdd');
    achados = achados.filter(function (ev) { return fmt(ev.getStartTime(), 'yyyyMMdd') === d0; });
  }
  return { lista: achados, dia: achados.length ? achados[0].getStartTime() : ini, onde: temData ? diaCurto(ini) : 'nos próximos 30 dias' };
}
function descEv(ev) {
  return ev.getTitle() + ' ' + (ev.isAllDayEvent() ? '(dia todo)' : 'às ' + fmt(ev.getStartTime(), 'HH:mm'));
}

function excluir(p) {
  const a = acharEventos(p);
  if (a.erro) return a.erro;
  if (!a.lista.length) return 'Nenhum compromisso "' + p.titulo + '" ' + (a.onde.indexOf('próximos') >= 0 ? a.onde : 'em ' + a.onde) + '.';
  if (p.previa === '1')
    return 'Encontrado' + (a.lista.length > 1 ? 's ' + a.lista.length : '') + ': ' + a.lista.map(descEv).join('; ') + ', ' + diaCurto(a.dia) +
           (a.lista.length > 1 ? '. Pergunte se apaga um ou todos.' : '. Pergunte se confirma apagar.');
  if (a.lista.length > 1 && p.quantos !== 'todos' && p.quantos !== 'um')
    return 'Achei ' + a.lista.length + ': ' + a.lista.map(descEv).join('; ') + '. Pergunte se apaga um ou todos.';
  const apagar = p.quantos === 'um' ? a.lista.slice(0, 1) : a.lista;
  const d0 = descEv(apagar[0]);
  apagar.forEach(function (ev) { ev.deleteEvent(); });
  return (apagar.length > 1 ? 'Apagados ' + apagar.length + ' compromissos: ' : 'Apagado: ') + d0 + ', ' + diaCurto(a.dia) + '.';
}

// editar: titulo/data/hora acham o compromisso; novo_titulo, nova_data, nova_hora, nova_dur mudam
function editar(p) {
  const a = acharEventos(p);
  if (a.erro) return a.erro;
  if (!a.lista.length) return 'Nenhum compromisso "' + p.titulo + '" ' + (a.onde.indexOf('próximos') >= 0 ? a.onde : 'em ' + a.onde) + '.';
  if (a.lista.length > 1) return 'Achei ' + a.lista.length + ': ' + a.lista.map(descEv).join('; ') + '. Pergunte qual (diga a hora).';
  const ev = a.lista[0];
  const antes = descEv(ev) + ', ' + diaCurto(ev.getStartTime());
  const ndata = /^\d{4}-\d{2}-\d{2}$/.test(p.nova_data || '') ? p.nova_data : fmt(ev.getStartTime(), 'yyyy-MM-dd');
  const nhora = /^\d{1,2}:\d{2}$/.test(p.nova_hora || '') ? p.nova_hora : (ev.isAllDayEvent() ? '' : fmt(ev.getStartTime(), 'HH:mm'));
  const durAtual = Math.round((ev.getEndTime() - ev.getStartTime()) / 60000);
  const dur = parseInt(p.nova_dur, 10) || (ev.isAllDayEvent() ? 60 : durAtual);
  let depois;
  if (nhora) {
    const ini = Utilities.parseDate(ndata + ' ' + nhora, fuso(), 'yyyy-MM-dd HH:mm');
    const fim = new Date(ini.getTime() + dur * 60000);
    depois = (p.novo_titulo || ev.getTitle()) + ' às ' + fmt(ini, 'HH:mm') + ', ' + diaCurto(ini) + ' (até ' + fmt(fim, 'HH:mm') + ')';
    if (p.previa === '1') return 'Vai mudar: ' + antes + ' -> ' + depois + '. Pergunte se confirma.';
    ev.setTime(ini, fim);
  } else {
    const dia = diaDe(ndata);
    depois = (p.novo_titulo || ev.getTitle()) + ' (dia todo), ' + diaCurto(dia);
    if (p.previa === '1') return 'Vai mudar: ' + antes + ' -> ' + depois + '. Pergunte se confirma.';
    ev.setAllDayDate(dia);
  }
  if (p.novo_titulo) ev.setTitle(p.novo_titulo);
  return 'Alterado: ' + antes + ' -> ' + depois + '.' + (ev.getGuestList().length ? ' Os convidados recebem a atualização.' : '');
}

// ---------------------------------------- TAREFAS -----------------------------------------------
// Precisam do serviço avançado "Tasks API" (Serviços (+) > Tasks API).
function semTasks() { return typeof Tasks === 'undefined'; }
function tarefaCriar(p) {
  if (semTasks()) return 'ERRO: ative no script: Serviços (+) > Tasks API.';
  const titulo = String(p.titulo || '').trim();
  if (!titulo) return 'ERRO: falta o título da tarefa.';
  const t = { title: titulo };
  if (/^\d{4}-\d{2}-\d{2}$/.test(p.data || '')) t.due = p.data + 'T00:00:00.000Z';
  Tasks.Tasks.insert(t, '@default');
  return 'Tarefa criada: ' + titulo + (t.due ? ' (para ' + diaCurto(diaDe(p.data)) + ')' : '') + '.';
}
function tarefasAbertas() {
  const r = Tasks.Tasks.list('@default', { showCompleted: false, maxResults: 50 });
  return (r.items || []).filter(function (t) { return t.title; });
}
function tarefasListar() {
  if (semTasks()) return 'ERRO: ative no script: Serviços (+) > Tasks API.';
  const it = tarefasAbertas();
  if (!it.length) return 'Nenhuma tarefa pendente.';
  return it.length + ' tarefa(s) pendente(s):\n' + it.slice(0, 10).map(function (t) {
    return '- ' + t.title + (t.due ? ' (para ' + diaCurto(diaDe(t.due.slice(0, 10))) + ')' : '');
  }).join('\n') + (it.length > 10 ? '\n... e mais ' + (it.length - 10) + '.' : '');
}
function tarefaConcluir(p) {
  if (semTasks()) return 'ERRO: ative no script: Serviços (+) > Tasks API.';
  const b = String(p.titulo || '').trim().toLowerCase();
  const it = tarefasAbertas().filter(function (t) { return bate(t.title, b); });
  if (!it.length) return 'Nenhuma tarefa pendente com "' + p.titulo + '".';
  if (it.length > 1) return 'Achei ' + it.length + ': ' + it.map(function (t) { return t.title; }).join('; ') + '. Pergunte qual.';
  Tasks.Tasks.patch({ status: 'completed' }, '@default', it[0].id);
  return 'Tarefa concluída: ' + it[0].title + '.';
}

// --------------------------------------- CONTATOS -----------------------------------------------
function contato(nome) {
  nome = String(nome).trim();
  if (!nome) return 'ERRO: diga o nome da pessoa.';
  const chave = nome.toLowerCase().normalize('NFD').replace(/[\u0300-\u036f]/g, '');
  for (const k in CONTATOS) {
    const kk = k.toLowerCase().normalize('NFD').replace(/[\u0300-\u036f]/g, '');
    if (kk === chave || kk.indexOf(chave) >= 0 || chave.indexOf(kk) >= 0) return 'Encontrado: ' + k + ' <' + CONTATOS[k] + '>';
  }
  // procura nos e-mails trocados (de e para) quem tem esse nome
  const achados = {};
  GmailApp.search('"' + nome + '" newer_than:2y', 0, 30).forEach(function (th) {
    th.getMessages().forEach(function (m) {
      [m.getFrom(), m.getTo(), m.getCc()].join(',').split(',').forEach(function (end) {
        const em = (end.match(/[^<\s"]+@[^>\s"]+/) || [])[0];
        if (!em) return;
        const n = remetente(end).toLowerCase().normalize('NFD').replace(/[\u0300-\u036f]/g, '');
        if (n.indexOf(chave) >= 0 || em.toLowerCase().indexOf(chave.split(' ')[0]) >= 0) {
          achados[em.toLowerCase()] = (achados[em.toLowerCase()] || { nome: remetente(end), n: 0 });
          achados[em.toLowerCase()].n++;
        }
      });
    });
  });
  const lista = Object.keys(achados).sort(function (a, b) { return achados[b].n - achados[a].n; });
  if (!lista.length) return 'Não achei o e-mail de "' + nome + '". Peça para o usuário cadastrar na lista CONTATOS do script.';
  if (lista.length === 1) return 'Encontrado: ' + achados[lista[0]].nome + ' <' + lista[0] + '>';
  return 'Mais de uma pessoa: ' + lista.slice(0, 3).map(function (e) { return achados[e].nome + ' <' + e + '>'; }).join('; ') +
         '. Pergunte ao usuário qual.';
}

// ---------------------------------------- E-MAIL ------------------------------------------------
function remetente(s) {                    // "Fulano <fulano@x.com>" -> "Fulano"
  const m = String(s).match(/^\s*"?([^"<]+?)"?\s*</);
  return m ? m[1].trim() : String(s).replace(/[<>]/g, '').trim();
}
function quandoFoi(d) {
  const hoje = fmt(new Date(), 'yyyy-MM-dd');
  return fmt(d, 'yyyy-MM-dd') === hoje ? 'hoje ' + fmt(d, 'HH:mm') : diaCurto(d);
}

function emails() {
  const total = GmailApp.getInboxUnreadCount();
  if (!total) return 'Nenhum e-mail não lido na caixa de entrada.';
  const threads = GmailApp.search('in:inbox is:unread', 0, 8);
  const linhas = threads.map(function (th) {
    const msgs = th.getMessages();
    const m = msgs[msgs.length - 1];
    return '- ' + remetente(m.getFrom()) + ': ' + (th.getFirstMessageSubject() || '(sem assunto)') + ' (' + quandoFoi(m.getDate()) + ')';
  });
  return total + ' conversa(s) não lida(s). As mais recentes:\n' + linhas.join('\n');
}

function ler(busca) {
  busca = String(busca).trim();
  if (!busca) return 'ERRO: diga o remetente ou o assunto.';
  const threads = GmailApp.search('in:inbox ' + busca, 0, 1);
  if (!threads.length) return 'Nenhum e-mail encontrado para "' + busca + '".';
  const msgs = threads[0].getMessages();
  const m = msgs[msgs.length - 1];
  let corpo = m.getPlainBody()
    .replace(/https?:\/\/\S+/g, '')          // tira links
    .replace(/^>.*$/gm, '')                 // tira citações de respostas anteriores
    .replace(/\s+/g, ' ')
    .trim();
  if (corpo.length > 900) corpo = corpo.slice(0, 900) + '...';
  return 'De: ' + remetente(m.getFrom()) + '\nAssunto: ' + (m.getSubject() || '(sem assunto)') +
         '\nQuando: ' + quandoFoi(m.getDate()) + '\nTexto: ' + corpo;
}

// ------------------------------ ENVIAR / RESPONDER (com confirmação) ------------------------------
function enviar(p) {
  const para = String(p.para || '').trim();
  if (!/^[^@\s]+@[^@\s]+\.[^@\s]+$/.test(para)) return 'ERRO: destinatário sem e-mail válido. Use a ação contato antes.';
  const assunto = String(p.assunto || '').trim() || '(sem assunto)';
  const corpo = String(p.texto || '').trim();
  if (!corpo) return 'ERRO: falta o texto do e-mail.';
  if (p.previa === '1') return 'Vai enviar para ' + para + ', assunto "' + assunto + '", texto: "' + corpo + '". Leia para o usuário e pergunte se confirma.';
  GmailApp.sendEmail(para, assunto, corpo + '\n\n-- Enviado pela Voyager');
  return 'E-mail enviado para ' + para + ' (assunto: ' + assunto + ').';
}
function responder(p) {
  const busca = String(p.busca || '').trim();
  const corpo = String(p.texto || '').trim();
  if (!busca) return 'ERRO: diga de quem ou sobre o quê é o e-mail.';
  if (!corpo) return 'ERRO: falta o texto da resposta.';
  const th = GmailApp.search('in:inbox ' + busca, 0, 1);
  if (!th.length) return 'Nenhum e-mail encontrado para "' + busca + '".';
  const msgs = th[0].getMessages(), m = msgs[msgs.length - 1];
  const alvo = remetente(m.getFrom()) + ' (assunto: ' + (m.getSubject() || '(sem assunto)') + ', ' + quandoFoi(m.getDate()) + ')';
  if (p.previa === '1') return 'Vai responder ' + alvo + ' com: "' + corpo + '". Leia para o usuário e pergunte se confirma.';
  m.reply(corpo + '\n\n-- Enviado pela Voyager');
  return 'Resposta enviada para ' + alvo + '.';
}
