<div align="center">

<img src="assets/banner.svg" alt="veloreg" width="100%">

**Registradores fixos para a área de transferência do KDE Plasma.**
Um ícone na bandeja, ao lado do Klipper. Um clique abre, outro copia.

![C17](https://img.shields.io/badge/C-17-bd93f9?style=flat-square&logo=c&logoColor=white)
![clang](https://img.shields.io/badge/built%20with-clang-282a36?style=flat-square&logo=llvm)
![KDE Plasma](https://img.shields.io/badge/KDE%20Plasma-6%20·%20Wayland-ff79c6?style=flat-square&logo=kde&logoColor=white)
![single file](https://img.shields.io/badge/main.c-um%20arquivo%20só-50fa7b?style=flat-square)

</div>

---

```text
$ veloreg --list
r0   texto     e-mail pessoal
r1   texto     ssh produção
r2   secreto   token da api
```

## A ideia

Uma CPU guarda o que usa toda hora em **registradores**: poucos, fixos e sempre
à mão. O `veloreg` faz o mesmo com a área de transferência. O Klipper fica com o
histórico, que vai e vem. Os registradores `r0`, `r1`, `r2`… ficam com o que você
**sempre** precisa: e-mails, comandos, endereços, tokens e senhas.

O Klipper só passou a fixar itens no Plasma 6.5. Este app nasceu no 6.3, e
continua útil depois disso, porque separa o que é fixo do que é histórico e trata
senhas de um jeito especial.

## Recursos

- **Ícone na bandeja**, ao lado do Klipper. Clique para abrir e fechar.
- **Popup nativo do Plasma**: colado ao painel (layer-shell), cantos
  arredondados, **blur do KWin** e paleta Dracula.
- **Busca enquanto digita**, por nome, conteúdo ou registrador (`r2`).
  `↓` vai para a lista, `Enter` copia, `Esc` fecha.
- **Gravar, editar, reordenar e apagar** pelo próprio popup. Os botões aparecem
  ao passar o mouse, e apagar pede um segundo clique.
- **Registradores secretos**:
  - aparecem como `••••••••` e a busca não olha o conteúdo deles;
  - são copiados com a dica `x-kde-passwordManagerHint=secret`, então o
    **Klipper não guarda no histórico**;
  - **saem da área de transferência depois de 30 segundos**.
- **Um arquivo de dados só**: `~/.veloreg`, uma lista JSON com permissão `600`.
  Você pode editar na mão; o popup recarrega sozinho.
- **Um arquivo de código só**: `main.c`, C17, compilado com clang e endurecido
  (FORTIFY, stack protector, PIE, RELRO).

## Requisitos

| | testado com |
|---|---|
| Sistema | Debian 13 (trixie) |
| Desktop | KDE Plasma 6.3 em **Wayland** (KWin) |
| Compilador | clang 19 |
| Bibliotecas | GTK 3.24, gtk-layer-shell 0.9, json-glib 1.10, wayland-client 1.23 |

Deve funcionar em qualquer distro com Plasma 6 em Wayland. Em X11 ou em outro
desktop, o app abre, mas sem o popup colado ao painel e sem o blur.

## Instalação

```bash
git clone https://github.com/Colgate13/veloreg.git
cd veloreg
make deps      # instala as dependências (Debian/Ubuntu, pede sudo)
make install   # compila, instala em ~/.local/bin e liga no login
veloreg &      # inicia agora (nos próximos logins inicia sozinho)
```

Prefere que o binário instalado aponte para o checkout, para desenvolver? Use
`make link` em vez de `make install`: ele cria um symlink em `~/.local/bin`.

O `make install` faz três coisas:

1. copia o binário para `~/.local/bin/veloreg`;
2. instala os ícones em `~/.local/share/icons/hicolor/scalable/apps/`;
3. cria `~/.config/autostart/veloreg.desktop`, para iniciar no login.

Para instalar em outro lugar, use `make install PREFIX=/opt/veloreg`.

## Uso

| ação | como |
|---|---|
| abrir / fechar | clique no ícone na bandeja, ou `veloreg --toggle` |
| copiar | clique no registrador, ou busque e tecle `Enter` |
| gravar novo | botão `+` |
| editar / mover / apagar | passe o mouse sobre o registrador |
| listar no terminal | `veloreg --list` (nunca mostra o conteúdo dos secretos) |
| encerrar | `veloreg --quit` |

Dica: em *Configurações do sistema → Atalhos*, crie um atalho para o comando
`veloreg --toggle`. Sem um clique na bandeja, o popup abre no monitor principal.

## O arquivo `~/.veloreg`

```json
[
  { "label": "e-mail pessoal", "text": "voce@exemplo.com", "secret": false },
  { "label": "token da api",   "text": "tok_xxxxxxxx",     "secret": true }
]
```

- `label` e `text` são texto; `secret` é `true` ou `false`.
- O app grava de forma atômica (arquivo temporário, `fsync` e `rename`) e com
  permissão `600`.
- **Ele nunca sobrescreve um arquivo que não conseguiu ler.** Se o JSON estiver
  inválido, se um campo tiver o tipo errado (por exemplo `"secret": "true"`, com
  aspas), ou se houver um caractere nulo, o popup mostra o problema e não grava
  nada até você corrigir.
- Mudanças feitas por fora (editor, script, outra máquina) são recarregadas antes
  de qualquer gravação. Se você estava editando um registrador que mudou por fora,
  o seu texto é gravado como um registrador novo, e nada se perde.

> [!WARNING]
> O conteúdo fica em **texto puro** no seu home, protegido só pela permissão
> `600`. Para senhas importantes de verdade, use um gerenciador como o KeePassXC.
> Não versione o `~/.veloreg` (o `.gitignore` deste projeto já o bloqueia).

## Segurança

- Secretos: fora do histórico do Klipper, limpos da área de transferência em 30 s
  e apagados da memória (`explicit_bzero`) quando não são mais necessários.
- O processo se marca como não "dumpável" (`PR_SET_DUMPABLE=0`): sem core dump
  e sem `ptrace` de outros processos do mesmo usuário.
- A interface D-Bus da bandeja só abre e fecha o popup. Nada do conteúdo passa
  pelo D-Bus.
- A colagem é escrita sem bloquear a interface, então um programa que não lê o
  pipe não trava o app.

## Comandos do `make`

```text
make            compila ./veloreg (release, endurecido)
make debug      compila ./veloreg-debug com ASan, UBSan e ganchos de teste
make run        compila e roda em primeiro plano
make deps       instala as dependências (apt)
make install    instala em ~/.local/bin, ícones e autostart
make link       igual, mas com symlink para este checkout
make uninstall  remove binário, ícones e autostart (mantém o ~/.veloreg)
make format     formata com clang-format (estilo LLVM)
make lint       análise estática com clang --analyze
make help       lista tudo
```

## Como funciona

Tudo está no `main.c`, separado por seções:

| peça | como |
|---|---|
| ícone na bandeja | `StatusNotifierItem` implementado direto no GDBus |
| popup | GTK 3 + `gtk-layer-shell`, posicionado pelas coordenadas do clique |
| blur | protocolo `org_kde_kwin_blur` do KWin, com região de cantos arredondados |
| copiar | protocolo `wlr-data-control` (o mesmo que o Klipper usa), com o GTK de reserva |
| dados | `json-glib`, gravação atômica, `GFileMonitor` para recarregar |
| instância única | `GApplication` (`com.veloware.veloreg`) |

## Desinstalar

```bash
make uninstall
rm ~/.veloreg   # só se quiser apagar também os seus registradores
```

<div align="center">
<sub><b>velo</b>reg · um projeto <a href="https://github.com/Colgate13">Veloware</a></sub>
</div>
