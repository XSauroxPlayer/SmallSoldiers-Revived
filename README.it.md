# Small Soldiers Revived

*[Read in English](README.md)*

[![Support me on Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/xsauroxplayer)

![Una battaglia a 1280x960](docs/screenshot.png)

**Small Soldiers: Globotech Design Lab** (Hasbro Interactive, 1998) su Windows 10 e 11. Sui Windows moderni il
gioco non parte più. Questo progetto gli dà un nuovo `ddraw.dll`: DirectDraw e Direct3D 5 riscritti da zero, che
disegnano il 3D del gioco con Direct3D 11 alla risoluzione del monitor.

Il gioco non viene modificato. La correzione è una sola DLL accanto al gioco, più un file di impostazioni.

## Giocare

1. Scarica `SmallSoldiers-Revived.zip` dalla pagina [Releases](../../releases) ed estrailo.
2. Avvia `Small Soldiers\SmallSoldiers.exe`.

Non serve installare niente né avere il CD. Il gioco va in una finestra senza bordi a schermo intero, ingrandito
sul monitor con le sue proporzioni 4:3 originali.

| Tasto | Azione |
| --- | --- |
| `W` `A` `S` `D` | movimento |
| `J` `K` `L` | azioni 1, 2, 3 |
| `U` `I` `O` | azioni 4, 5, 6 |
| `Spazio` | tenuto premuto insieme a un'azione: il secondo gruppo di azioni |

Questi tasti si aggiungono allo schema "Tastiera 2" del gioco (tastierino numerico e il blocco
Ins/Home/PagSu/Canc/Fine/PagGiù). Lo schema è quello predefinito e continua a funzionare. Nei menu si usa il mouse.

## Impostazioni

`smallsoldiers.ini`, accanto al gioco:

| Chiave | Valori |
| --- | --- |
| `mode` | `fullscreen` (senza bordi, predefinito) o `window` |
| `renderer` | `gpu` Direct3D 11 (predefinito) o `cpu`, via software, se la scheda video dà problemi |
| `filter` | `sharp` netto (predefinito) o `smooth` sfumato |
| `integer_scale` | `1` ingrandisce solo per multipli interi (predefinito), `0` riempie lo schermo |
| `render_scale` | il 3D disegnato a questo multiplo di 640x480: `0` grande quanto l'immagine sullo schermo (predefinito), `1` originale, fino a `8`. Più grande dell'immagine sullo schermo dà bordi più lisci |
| `capture` (`[mouse]`) | `auto` tiene il mouse dentro l'immagine solo a schermo intero (predefinito), `on`, `off` |
| `log` (`[debug]`) | `ddraw_log.txt`: `0` niente, `1` avvio e problemi (predefinito), `2` tutto |
| `[keys]` | `TastoDelGioco=TuoTasto, ...` rimappa i tasti; le righe predefinite danno lo schema WASD qui sopra |

## Cosa sistema

- **Il gioco non parte.** Windows 11 non offre modi video a 16 bit e il suo DirectDraw rifiuta di cambiarli. La
  vecchia strada di Direct3D 5 si blocca dentro il driver della scheda video. Il nuovo `ddraw.dll` fa tutto quello che
  il gioco usa: superfici, flip, blit, palette, color key, texture e il dispositivo Direct3D 5. Per disegnare non usa
  niente del DirectDraw di sistema.
- **Alta risoluzione.** Il gioco crede ancora di andare a 640x480. Il suo 3D però viene disegnato alla grandezza che
  ha sullo schermo, o più grande, e le scritte sopra il 3D alla stessa scala. Video, menu e 2D vengono ingranditi.
- **Scheda video.** Trasformazioni e luci funzionano come il gioco si aspetta. I pixel (texture, trasparenze,
  nebbia, alpha test, z-buffer) li disegna Direct3D 11. Come riserva resta un disegno via software distribuito su
  tutti i core della CPU.
- **Controllo del CD.** Il gioco legge i dati dalla sua cartella.
- **Mouse.** Su Windows 11 il mouse DirectInput esclusivo del gioco blocca il cursore. Così viene condiviso con
  Windows, e il cursore viene riportato sull'immagine ingrandita.
- **Ombre.** Le ombre morbide dei personaggi hanno bisogno di un formato di texture con più di un bit di
  trasparenza. Quel formato viene offerto per primo, perché il gioco prende il primo che gli va bene.

I dettagli tecnici sono in [NOTES.md](NOTES.md), in inglese.

## Compilare

Serve Visual Studio 2022 con gli strumenti C++ per desktop. `build.bat` crea `wrapper\build\ddraw\Release\ddraw.dll`.

Per creare lo zip della release da un'immagine del CD originale (serve 7-Zip):

```
powershell -ExecutionPolicy Bypass -File tools\make_dist.ps1 -Iso percorso\di\GLOBOTECH.iso
```

## Repository

| Percorso | Contenuto |
| --- | --- |
| `wrapper/src` | il `ddraw.dll`: `ddraw.c` DirectDraw, `surface.c` superfici, `d3d.c` oggetti Direct3D 5, `raster.c` trasformazioni, luci e disegno software, `gpu.c` disegno con Direct3D 11, `present.c` finestra e ingrandimento, `input.c` DirectInput e rimappatura dei tasti, `dd_main.c` avvio e controllo del CD |
| `wrapper/smallsoldiers.ini` | impostazioni predefinite |
| `tools/` | `make_dist.ps1` zip della release, `run_test.ps1` prove, script di esportazione per Ghidra, utilità in Python |
| `NOTES.md` | come il gioco usa Windows, cosa è stato scoperto e come la correzione vi corrisponde |

La DLL è sotto licenza MIT. Small Soldiers e i suoi dati appartengono ai rispettivi titolari dei diritti.

## Supporto

Questo progetto è gratuito. Se ti è utile, puoi [offrirmi un caffè su Ko-fi](https://ko-fi.com/xsauroxplayer).
