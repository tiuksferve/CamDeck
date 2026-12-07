# CamDeck: notas para o Claude Code

Câmara XIAO ESP32-S3 Sense (sensor **OV3660**, máx. QXGA 2048×1536, PSRAM 8 MB, microfone PDM) ligada ao
uConsole CM5 só por USB. Firmware ESP-IDF em `firmware/`, servidor `host/camd.py` (Flask, porta **8090**,
palavra-passe), interface em `host/web/`. Documentação em pt-PT ("ecrã", "ficheiro", "câmara").
Protocolo e decisões técnicas: `docs/arquitetura.md`.

## Como trabalhar
- **Python:** `/usr/bin/python3` (o `python3` do PATH é um venv sem Flask/PIL/pyserial).
- **Serviço:** `systemctl --user restart camd`; logs com `journalctl --user -u camd -f` (os logs do ESP aparecem como `esp: ...`).
- **Firmware:** `firmware/flash.sh` (usa `firmware/env.sh`, toolchain Xtensa; build em `/dev/shm/camdeck-build`;
  pára e volta a ligar o camd). Porta: `$CAMDECK_PORT` ou `/dev/esp-cam`. Subir `CAMDECK_FW_VERSION` em `firmware/main/main.c`.
- **Teste do protocolo sem o camd:** parar o serviço e `python3 host/camlink.py <porta>` (hello, bench, fps por resolução, foto).
- **Ver a interface:** o Chrome headless não espera pelo MJPEG; para capturas usar o protocolo DevTools com espera real.
- **Análise (IA):** `setup/install-ai.sh` (venv `~/.local/share/camdeck/ai-venv`, modelos em `.../models`).
  O worker (`host/ai/worker.py`) corre nesse venv, nunca no Python do sistema. Teste isolado: lançar o
  worker com `-I` e falar com ele por stdin/stdout (ver `docs/arquitetura.md`).
- **Git:** sem dados pessoais nos ficheiros (o número de série da placa só vai para `/etc/udev` e `~/.config`).

## Estado (20/11/2026)
- Firmware 0.1.0 a funcionar: vídeo até QXGA, fotos, microfone, estatísticas, logs pela USB.
- camd: stream MJPEG, fotos, gravação MP4 com som, galeria, ajustes persistentes, SSE, login.
- Serviço systemd do utilizador ativo. A configuração usa a porta `/dev/serial/by-id/...` da câmara
  porque a regra udev (`setup/make-udev-rule.sh`, precisa de sudo) ainda não foi instalada.

## Cuidados conhecidos
- **Dois ESP32 (303a:1001):** a regra `99-esp-dash.rules` instalada já filtra pelo número de série da placa
  do DashDeck, por isso `/dev/esp-dash` nunca aponta para a câmara. `setup/make-udev-rule.sh` só acrescenta
  `/dev/esp-cam` (o `SYMLINK-=` não existe neste udev: a linha era recusada inteira).
- A USB Full Speed limita o débito a ~890 KB/s: HD ~10 fps, QXGA ~3 fps.
- PSRAM DMA do esp32-camera tem de ficar desligado com o OV3660 (NO-SOI acima de SVGA).

## Análise de imagem (21/11/2026, camd 0.2.0)
- Objetos (YOLO11n/YOLOX-nano), pose e gestos, caras (YuNet), humor (FER+), idade/género (InsightFace),
  reconhecimento (SFace, pessoas em `~/.local/share/camdeck/faces`), QR/códigos de barras. Eventos em
  `~/.local/share/camdeck/events`. Aba "Análise" e botões rápidos no Ao vivo.
- Só CPU. O YOLO11n é exportado na instalação (não há ONNX oficial).
- **Nunca sobrecarregar o uConsole:** a 21/11, nas baterias e com o CPU no máximo vários minutos, o AXP228 deixou
  de responder (ecrã apagado, USB parada; só voltou desligando tudo). Agora há regulador (`budget()` em
  `analyzer.py`; sem corrente só corre com a bateria > 70 %), poupança no worker e `host/power.py` (avisos de bateria, pausa automática). Nada de
  benchmarks longos em todos os núcleos nem instalações pesadas (PyTorch) sem avisar o utilizador.
- Falta testar com uma pessoa à frente da câmara: registo de caras e reconhecimento ao vivo.

## Modo solo (02/12/2026, firmware 0.2.0, camd 0.3.0)
- Gravação em loop no microSD sem o uConsole (`firmware/main/solo.c`), recuperação em `host/solo.py`,
  separador "Modo solo". Cartão de 32 GB na câmara. Testado com o uConsole ligado ("test"): segmentos,
  loop, transferência (~730 KB/s) e MP4 com som alinhado.
- Falta testar a sério: modo solo ligado + câmara num carregador sem o uConsole, depois recuperar.
- Cartão em modo SD de 1 bit (firmware 0.2.1, testado: 75 s HD a 10 q/s sem perdas, transferência ~900 KB/s)
  para o LED do GPIO21 não piscar; recurso em SPI se o cartão
  ficou em SPI (reinício sem cortar a energia, p. ex. depois de gravar firmware antigo).
- O `sdkconfig` está no .gitignore: as opções novas vão para `sdkconfig.defaults` **e** para o `sdkconfig`.

## Ideias seguintes
Timelapse, deteção de movimento, gatilhos (foto/gravação automática por evento), escuta do som ao vivo no browser.
- Box "Câmara" do DashDeck feita (21/11): usa o token local (`~/.config/camdeck/local-token`, só de 127.0.0.1)
  e `/api/frame.jpg?after=n` (cabeçalho `X-Frame`). Não mudar estes dois sem atualizar `DashDeck/host/camclient.py`.
