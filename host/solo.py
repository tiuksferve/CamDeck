"""
solo.py — modo solo: gravação em loop no cartão microSD da câmara, sem o uConsole.

A câmara grava sozinha quando o modo solo está ligado e não há host USB (num carregador ou
powerbank): segmentos de 1 minuto em /sdcard/camdeck/sSSSSS_NNNNN.cdk, ficando só os últimos
N minutos (firmware/main/solo.c). Ligada ao uConsole volta ao normal, e este módulo:

- liga/desliga e configura o modo solo (comando "solo"; fica guardado na câmara);
- lista o cartão ("sd") agrupado por sessão (uma por gravação; ~1 min por segmento);
- recupera segmentos: transfere-os pela USB ("sd_get", ~850 KB/s) para videos_dir/.solo/ e
  converte cada sessão num MP4 da galeria (SOLO_S<sessão>_<min>-<min>.mp4);
- apaga segmentos ou formata o cartão.

Os segmentos usam os pacotes da USB (cabeçalho de 20 bytes com CRC). Na conversão os quadros
são postos a um ritmo constante pela hora de captura (o vídeo e o som ficam alinhados mesmo
com quadros perdidos ou meio ritmo por calor) e o som é colado em sequência, com silêncio nos
buracos. O último pacote de cada sessão costuma estar cortado (a energia foi-se): é ignorado.

A conversão (libx264) corre com nice e 2 threads (1 na bateria) para não sobrecarregar o uConsole.
"""

import json
import logging
import os
import re
import shutil
import subprocess
import threading
import time
import zlib

from camera import CameraError, ERRORS
from camlink import HDR, MAGIC, PKT_AUDIO, PKT_FILE, PKT_JPEG, PKT_JSON

log = logging.getLogger("camdeck.solo")

SEG_RE = re.compile(r"^s(\d{5})_(\d{5})\.cdk$")
CHUNK = 1024 * 1024                 # bytes por pedido sd_get (~1,2 s pela USB)
RATE = 16000
BYTES_PER_MS = RATE * 2 // 1000
RESYNC_MS = 250                     # o som só é realinhado pelo relógio se se afastar mais do que isto
SIZES_OK = {"QVGA", "CIF", "HVGA", "VGA", "SVGA", "XGA", "HD", "SXGA", "UXGA", "FHD", "QXGA"}


class Cancelled(Exception):
    pass


# ── leitura dos segmentos ───────────────────────────────────────────────────
def read_packets(path):
    """Pacotes válidos de um segmento: (tipo, ts, offset do conteúdo, tamanho, conteúdo ou None).
    O conteúdo dos JPEG não é guardado (lê-se depois pelo offset) para poupar memória."""
    out = []
    with open(path, "rb") as f:
        data = f.read()
    i, n = 0, len(data)
    while True:
        i = data.find(MAGIC, i)
        if i < 0 or i + HDR.size > n:
            break
        _, typ, _, _, length, ts, crc = HDR.unpack_from(data, i)
        end = i + HDR.size + length
        if end > n or typ not in (PKT_JPEG, PKT_AUDIO, PKT_JSON):
            i += 1
            continue
        body = memoryview(data)[i + HDR.size:end]
        if zlib.crc32(body) != crc:
            i += 1
            continue
        keep = bytes(body) if typ != PKT_JPEG else None
        out.append((typ, ts, i + HDR.size, length, keep))
        i = end
    return out


class SoloService:
    def __init__(self, cfg, cam, media, rec, emit=None, power=None):
        self.cfg = cfg
        self.cam = cam
        self.media = media
        self.rec = rec
        self.emit = emit or (lambda ev, data: None)
        self.power = power
        self.card = None                # última resposta do "sd"
        self.job = None                 # recuperação em curso (progresso)
        self._cancel = threading.Event()
        self._lock = threading.Lock()
        self._rx = None                 # (ficheiro, nome) a receber
        self._rx_bytes = 0
        cam.add_file_listener(self._on_file)
        cam.add_ready_listener(self._on_ready)
        os.makedirs(self.raw_dir, exist_ok=True)

    @property
    def raw_dir(self):
        return os.path.join(self.cfg.path_of("videos_dir"), ".solo")

    # ── estado ─────────────────────────────────────────────────────────────
    def settings(self) -> dict:
        return (self.cam.info or {}).get("solo") or {}

    def public_state(self) -> dict:
        return {"settings": self.settings(), "card": self.card, "job": self.job,
                "connected": bool(self.cam.ready)}

    def _emit(self):
        self.emit("solo", self.public_state())

    def _request(self, cmd, timeout=5.0, **kw):
        if not self.cam.ready:
            raise CameraError("câmara desligada")
        r = self.cam.link.request(cmd, timeout=timeout, **kw)
        if r.get("r"):
            raise CameraError(ERRORS.get(r["r"], f"erro {r['r']}"))
        return r

    @staticmethod
    def _group(files) -> list:
        """[[nome, bytes], ...] -> sessões, a mais recente primeiro."""
        sessions = {}
        for name, size in files or []:
            m = SEG_RE.match(name)
            if not m:
                continue
            ses, seg = int(m.group(1)), int(m.group(2))
            s = sessions.setdefault(ses, {"session": ses, "segments": [], "bytes": 0})
            s["segments"].append({"name": name, "seg": seg, "bytes": size})
            s["bytes"] += size
        out = sorted(sessions.values(), key=lambda s: -s["session"])
        for s in out:
            s["segments"].sort(key=lambda x: x["seg"])
        return out

    def refresh(self) -> dict:
        r = self._request("sd", timeout=20)
        files = r.get("files") or []
        self.card = {k: r.get(k) for k in ("mounted", "total", "free", "err")}
        self.card["card"] = (r.get("card") or "").strip() or None     # nome do CID (muitos cartões não têm)
        self.card["sessions"] = self._group(files)
        self.card["bytes"] = sum(f[1] for f in files)
        self.card["count"] = len(files)
        if r.get("solo"):
            self.cam.info["solo"] = r["solo"]
        self._emit()
        return self.public_state()

    def _on_ready(self):
        """Câmara ligada: lê o cartão, para a interface mostrar logo o que a câmara gravou sozinha."""
        if not self.settings().get("size"):
            return                      # firmware sem modo solo
        try:
            st = self.refresh()
        except Exception as e:
            log.info("cartão: %s", e)
            return
        card = st.get("card") or {}
        if card.get("count"):
            log.info("cartão: %d min gravados em %d sessões", card["count"], len(card["sessions"]))

    # ── configuração ───────────────────────────────────────────────────────
    def configure(self, body: dict) -> dict:
        kw = {}
        for k in ("on", "mic"):
            if k in body:
                kw[k] = bool(body[k])
        for k, lo, hi in (("fps", 1, 15), ("quality", 6, 40), ("gain", 1, 16), ("minutes", 1, 1440),
                          ("test", 0, 600)):
            if k in body:
                v = int(body[k])
                if not lo <= v <= hi:
                    raise ValueError(f"{k} fora do intervalo {lo}–{hi}")
                kw[k] = v
        if "size" in body:
            if body["size"] not in SIZES_OK:
                raise ValueError("tamanho inválido")
            kw["size"] = body["size"]
        r = self._request("solo", **kw)
        if r.get("solo"):
            self.cam.info["solo"] = r["solo"]
        self.cam.emit("state", self.cam.public_state())
        self._emit()
        return self.public_state()

    def delete(self, names=None, all_=False) -> int:
        self._idle()
        kw = {"all": True} if all_ else {"names": [n for n in names or [] if SEG_RE.match(n)]}
        r = self._request("sd_rm", timeout=60, **kw)
        self.refresh()
        return r.get("n", 0)

    def format(self):
        self._idle()
        self._request("sd_format", timeout=120)
        self.refresh()

    def _idle(self):
        if self.job and self.job.get("phase") not in (None, "done", "error"):
            raise CameraError("há uma recuperação em curso")

    # ── recuperação ────────────────────────────────────────────────────────
    def recover(self, names, delete_after=False):
        names = sorted({n for n in names or [] if SEG_RE.match(n)})
        if not names:
            raise ValueError("nenhum segmento escolhido")
        if not self.card:
            self.refresh()
        sizes = {s["name"]: s["bytes"] for ses in self.card["sessions"] for s in ses["segments"]}
        missing = [n for n in names if n not in sizes]
        if missing:
            raise ValueError(f"não está no cartão: {missing[0]}")
        if self.rec.active:
            raise CameraError("pare a gravação antes de recuperar")
        with self._lock:
            self._idle()
            self._cancel.clear()
            self.job = {"phase": "download", "done": 0, "total": sum(sizes[n] for n in names),
                        "files": len(names), "file": None, "started": time.time(), "outputs": []}
        threading.Thread(target=self._run, args=(names, sizes, delete_after), name="solo-recover",
                         daemon=True).start()
        self._emit()

    def cancel(self):
        self._cancel.set()

    def _progress(self, **kw):
        self.job.update(kw)
        now = time.time()
        if now - self.job.get("_t", 0) > 0.5 or kw.get("phase"):
            self.job["_t"] = now
            self._emit()

    def _run(self, names, sizes, delete_after):
        try:
            done = 0
            for n in names:
                self._download(n, sizes[n], done)
                done += sizes[n]
            by_session = {}
            for n in names:
                by_session.setdefault(int(SEG_RE.match(n).group(1)), []).append(n)
            for ses, segs in sorted(by_session.items()):
                self._progress(phase="convert", file=f"sessão {ses}", conv=0)
                out = self._convert(ses, segs)
                if out:
                    self.job["outputs"].append(out)
            if delete_after:
                self._request("sd_rm", timeout=60, names=names)
            for n in names:
                try:
                    os.remove(os.path.join(self.raw_dir, n))
                except OSError:
                    pass
            self._progress(phase="done", finished=time.time())
            self.emit("media", {"kind": "videos"})
            try:
                self.refresh()
            except Exception:
                pass
        except Cancelled:
            self._progress(phase="error", error="cancelada")
        except Exception as e:
            log.exception("recuperação do cartão")
            self._progress(phase="error", error=str(e))
        finally:
            self._rx = None
            self._emit()

    # transferência ─────────────────────────────────────────────────────────
    def _on_file(self, payload: bytes):
        rx = self._rx
        if not rx or len(payload) < 4:
            return
        off = int.from_bytes(payload[:4], "little")
        rx.seek(off)
        rx.write(payload[4:])
        self._rx_bytes += len(payload) - 4

    def _download(self, name, size, done_before):
        path = os.path.join(self.raw_dir, name)
        part = path + ".part"
        self._progress(file=name)
        with open(part, "wb") as f:
            self._rx = f
            off, fails = 0, 0
            while off < size:
                if self._cancel.is_set():
                    raise Cancelled()
                want = min(CHUNK, size - off)
                self._rx_bytes = 0
                try:
                    r = self._request("sd_get", timeout=10 + want / 200_000, name=name, off=off, len=want)
                    size = r.get("size", size)
                    ok = r.get("sent") == want and self._rx_bytes == want
                except (TimeoutError, CameraError) as e:
                    log.warning("sd_get %s @%d: %s", name, off, e)
                    ok = False
                if not ok:
                    fails += 1
                    if fails > 4:
                        raise CameraError(f"falha a transferir {name}")
                    time.sleep(0.5)
                    continue
                fails = 0
                off += want
                self._progress(done=done_before + off)
            self._rx = None
        os.replace(part, path)

    # conversão ─────────────────────────────────────────────────────────────
    def _convert(self, ses, segs):
        meta, frames, audio = None, [], []
        for n in segs:
            path = os.path.join(self.raw_dir, n)
            for typ, ts, off, length, body in read_packets(path):
                if typ == PKT_JSON and meta is None:
                    try:
                        meta = json.loads(body)
                    except ValueError:
                        pass
                elif typ == PKT_JPEG:
                    frames.append((ts, path, off, length))
                elif typ == PKT_AUDIO:
                    audio.append((ts, body))
        if not frames:
            log.warning("sessão %d sem quadros", ses)
            return None
        meta = meta or {}
        frames.sort(key=lambda x: x[0])
        audio.sort(key=lambda x: x[0])
        fps = float(meta.get("fps") or 8)
        t0, t1 = frames[0][0], frames[-1][0]

        first = int(SEG_RE.match(segs[0]).group(2))
        last = int(SEG_RE.match(segs[-1]).group(2))
        base = f"SOLO_S{ses}_{first:02d}-{last:02d}" if first != last else f"SOLO_S{ses}_{first:02d}"
        vdir = self.cfg.path_of("videos_dir")
        name, i = f"{base}.mp4", 1
        while os.path.exists(os.path.join(vdir, name)):
            name, i = f"{base}_{i}.mp4", i + 1
        out = os.path.join(vdir, name)
        part = out + ".part.mp4"

        # som: alinhado pelo 1.º quadro, depois em sequência com silêncio nos buracos
        araw = os.path.join(self.raw_dir, f"S{ses}.pcm")
        has_audio = bool(audio)
        if has_audio:
            with open(araw, "wb") as f:
                pos = 0
                for ts, pcm in audio:
                    want = (ts - t0) * BYTES_PER_MS
                    drift = want - pos
                    if pos == 0 or abs(drift) > RESYNC_MS * BYTES_PER_MS:
                        if drift > 0:
                            f.write(b"\0" * drift)
                            pos += drift
                        elif drift < 0:
                            pcm = pcm[min(-drift, len(pcm)):]
                    f.write(pcm)
                    pos += len(pcm)

        threads = "1" if self.power and self.power.state.get("on_battery") else "2"
        cmd = ["nice", "-n", "15", "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
               "-f", "mjpeg", "-framerate", f"{fps:g}", "-i", "-"]
        if has_audio:
            cmd += ["-f", "s16le", "-ar", str(RATE), "-ac", "1", "-i", araw]
        cmd += ["-c:v", "libx264", "-preset", "veryfast", "-crf", str(self.cfg.get("video_crf")),
                "-threads", threads, "-pix_fmt", "yuv420p", "-vf", "scale=trunc(iw/2)*2:trunc(ih/2)*2"]
        if has_audio:
            cmd += ["-c:a", "aac", "-b:a", "64k", "-af", "highpass=f=80,apad", "-shortest"]
        cmd += ["-movflags", "+faststart", part]

        n_out = int((t1 - t0) * fps / 1000) + 1
        period = 1000.0 / fps
        t = time.time()
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stderr=subprocess.PIPE)
        files = {}
        try:
            j = 0
            for k in range(n_out):
                if self._cancel.is_set():
                    raise Cancelled()
                tk = t0 + k * period
                while j + 1 < len(frames) and frames[j + 1][0] <= tk + period / 2:
                    j += 1
                _, path, off, length = frames[j]
                f = files.get(path) or files.setdefault(path, open(path, "rb"))
                f.seek(off)
                jpeg = f.read(length)
                if k == min(4, n_out - 1):
                    self.media.save_video_thumb(name[:-4], jpeg)
                p.stdin.write(jpeg)
                if k % 40 == 0:
                    self._progress(conv=k / n_out)
            p.stdin.close()
            err = p.stderr.read().decode(errors="replace")
            if p.wait() != 0:
                raise RuntimeError(f"ffmpeg: {err.strip()[-400:]}")
        except BaseException:
            p.kill()
            p.wait()
            try:
                os.remove(part)
            except OSError:
                pass
            raise
        finally:
            for f in files.values():
                f.close()
            try:
                os.remove(araw)
            except OSError:
                pass
        os.replace(part, out)
        dur = n_out / fps
        self.media.write_meta("videos", name, {
            "frames": n_out, "fps": fps, "duration": round(dur, 2), "audio": has_audio,
            "size": meta.get("size"), "solo": {"session": ses, "segments": len(segs),
                                               "captured": len(frames)}})
        log.info("%s pronto: %d quadros (%d captados), %.0f s, convertido em %.0f s",
                 name, n_out, len(frames), dur, time.time() - t)
        return name
