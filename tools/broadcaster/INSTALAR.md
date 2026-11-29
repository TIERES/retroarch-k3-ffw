# Instalação do WE Camp Broadcaster no Windows

Este pacote leva o RetroArch compilado para o branch `feature/wecamp-broadcaster`, a DLL Kaillera, o núcleo PCSX-ReARMed e os lançadores. O script que reproduz o build está em `build\empacotar.ps1`. O pacote não inclui jogos, BIOS de PlayStation, FFmpeg, credenciais da WE Camp ou chave de transmissão do YouTube.

Este é o runtime de transmissão. Ele não instala o agente Windows que consulta o site, registra a presença do broadcaster e inicia partidas. Instale/configure esse agente separadamente, apontando-o para `C:\broadcaster`; sem ele, esta pasta sozinha não conecta o broadcaster ao site.

## Requisitos

- Windows 10/11 de 64 bits.
- Acesso à rede/servidor WE Camp e autorização para usar a conta configurada na `kailleraclient.dll`.
- Microsoft Visual C++ Redistributable 2015–2022 (x64), necessário para a DLL Kaillera.
- Uma cópia legal da BIOS de PlayStation usada pelas partidas, se o jogo exigir BIOS.
- FFmpeg para Windows com suporte a `libx264` e AAC. O `ffmpeg.exe` precisa estar no `PATH` ou ser informado em `WECAMP_FFMPEG_REAL`.
- Arquivo de jogo fornecido separadamente e autorizado para uso.

## Instalar o pacote

1. Extraia todo o ZIP em `C:\broadcaster`. Evite executar de dentro do ZIP.
2. Instale o FFmpeg e confirme que `ffmpeg.exe` está no `PATH`. Para a troca do vídeo de espera para o jogo no mesmo RTMP, configure as variáveis de ambiente do usuário que executará a transmissão:

   ```powershell
   [Environment]::SetEnvironmentVariable('WECAMP_FFMPEG', 'C:\broadcaster\ffmpeg-jogo.cmd', 'User')
   [Environment]::SetEnvironmentVariable('WECAMP_FFMPEG_REAL', 'C:\caminho\para\ffmpeg.exe', 'User')
   ```

   Se o FFmpeg estiver no `PATH`, `WECAMP_FFMPEG_REAL` pode ser `ffmpeg.exe`. Feche e reabra o processo/serviço depois de definir as variáveis.
3. Coloque a BIOS permitida em `C:\broadcaster\system` com o nome esperado pelo PCSX-ReARMed (normalmente `scph5501.bin` para jogos NTSC-U). Não distribua a BIOS dentro do pacote.
4. Coloque os arquivos de jogo autorizados em `C:\broadcaster\games`.
5. Configure o cliente/serviço WE Camp para usar esta pasta como diretório de trabalho. A DLL Kaillera deve permanecer ao lado de `retroarch.exe`; o core deve permanecer em `cores\pcsx_rearmed_libretro.dll`.

## Teste manual

Abra um terminal na pasta `C:\broadcaster` e execute:

```cmd
start-broadcast.cmd ID_DA_SESSAO "C:\broadcaster\games\jogo.bin" "C:\broadcaster\out\teste.flv" "Nome da sala"
```

Use uma sessão de teste e um arquivo local `.flv` primeiro. O comando precisa ser iniciado pelo fluxo WE Camp para que a DLL encontre a sessão ao vivo; uma sessão inexistente terminará por timeout. Logs ficam em `logs`.

Para transmissão real, o serviço fornece `WECAMP_STREAM_URL` com a URL RTMP e a chave. Não grave a chave no `.cmd`, no `.cfg`, em tarefas compartilhadas ou no ZIP. Defina-a como segredo no serviço que inicia a transmissão. O script usa por padrão 960×720, 4000 kbps e x264 `ultrafast` (cada um pode ser trocado por variável de ambiente; o agente passa o `stream_size` do `config.json`).

## Atualizar o pacote

No computador de build, mantenha este repositório ao lado dos repositórios `kaillera-client` e `pcsx_rearmed`. Instale MSYS2 MINGW64 com `make`, GCC e as dependências de build do RetroArch; compile/empacote com:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\broadcaster\empacotar.ps1
```

O ZIP é criado em `dist`. Se os binários dos repositórios vizinhos estiverem em outro lugar, informe `-KailleraDll` e `-PcsxCore`. Para escolher outra instalação do MSYS2, informe `-Bash`.
