# sekiro_crashfix

A small `dinput8.dll` that fixes the random crash of **Sekiro: Shadows Die Twice** (Steam, version 1.6.0.0) that some PCs get every few minutes, very often during loading screens.

*Version française plus bas.*

> **This is the compatibility build (`compat` branch).** It contains the full crash fix plus a fix that lets [SekiroFPSUnlockAndMoreNative](https://github.com/rootBrz/SekiroFPSUnlockAndMoreNative) run together with SekiroTSR (DLSS/DLAA). If you only need the crash fix, use the regular build.

## Symptoms

The game closes to the desktop without any message, typically after 5 to 20 minutes, often while loading (fast travel, death, entering an area). The Windows Event Viewer (Windows Logs → Application) shows an error like:

```
Faulting application name: sekiro.exe, version: 1.6.0.0
Faulting module name: sekiro.exe, version: 1.6.0.0
Exception code: 0xc0000005
Fault offset: 0x0000000001aa564f
```

The fault offset is usually `0x1aa564f`, `0x1aa566d` or `0x1aa573b`. Sometimes the faulting module is `ntdll.dll` instead. Verifying the game files, updating drivers or removing mods doesn't help.

## Install

1. Download `dinput8.dll` from the [Releases](../../releases) page (or build it yourself, see below).
2. Put it in the game folder, next to `sekiro.exe`. In Steam: right-click Sekiro → Manage → Browse local files.
3. Launch the game from Steam as usual.

A file `sekiro_crashfix.log` appears in the same folder. Its first line should say `loading sekiro_crashfix 1.1.0-compat`, and a few lines below you should see `fix applied` and `sekiro_crashfix 1.1.0-compat active`. If the version is different, an old copy of the DLL is still in the folder.

**Uninstall:** delete `dinput8.dll`. Nothing else is modified, on disk or in your save.

## Compatibility

- Sekiro **1.6.0.0, Steam** only. On any other version the DLL finds unexpected code, writes `ERROR: game code never found, fix NOT applied` to the log and does nothing else.
- It can't be used together with another mod that is also a `dinput8.dll` (for example Sekiro Mod Engine), since Windows loads only one file with that name.
- Sekiro has no online mode, so there is no ban risk.

### SekiroFPSUnlockAndMoreNative + SekiroTSR (DLSS)

With both mods installed, the game shows its menus and HUD but the 3D picture stays black, whatever the settings. The FPS mod creates a temporary Direct3D device a few seconds after start-up, only to look up some functions, and destroys it right away. SekiroTSR sees that device appear, moves its DLSS onto it, and is left without a picture when it is destroyed.

This build stops the FPS mod from creating that temporary device. Both mods then work: unlocked frame rate with DLSS/DLAA. The only FPS-mod feature this disables is its refresh-rate setting in exclusive fullscreen. When the FPS mod is detected, the log shows `compat: FPS mod … found`, then `compat: FPS mod's throwaway D3D11 device refused`. Without the FPS mod, this build behaves exactly like the regular one.

## What causes the crash

The game saves on a background thread, often several times a minute. Sometimes a save **fails to be written**, because another program has the save file open at that moment. When that happens, the game handles the error in the wrong order: it throws away the data of the failed save while the save task is still finishing. A few milliseconds later the task touches that data one last time. By then the memory belongs to the game's memory manager, which gets damaged, and the game crashes a little later, somewhere unrelated.

### Why only some PCs?

The bug only happens when a save fails, and on the PC where it was investigated, saves failed because **Synology Drive Client** was syncing the save folder. Right after each save it opened the file to upload it; when the game saved again a moment later, Windows refused it access ("file in use by another process"):

- with the sync client running: 3 of 8 saves failed in 2 minutes;
- with the sync client stopped: 0 of 23 saves failed.

Any program that opens files in `%AppData%\Sekiro` right after they change can cause it: cloud sync and backup tools (Synology Drive, OneDrive, Dropbox, Google Drive…), and possibly antivirus scanners.

**Workaround without the DLL:** exclude `%AppData%\Sekiro` from your sync or backup program, or pause it while playing.

## What the DLL does

1. **Fixes the order.** When a save fails, the game now waits until the save task has finished before throwing its data away, which is what it already does for saves that succeed. The failed save is otherwise handled exactly as before; the next save, a few seconds later, writes everything again.
2. **Safety net.** Save data the game throws away is kept in memory until nothing uses it any more, and every memory release is checked before the game performs it. Even if the fix above could not apply, the crash can't happen.

No file on disk is modified. The full analysis is in [docs/TECHNICAL.md](docs/TECHNICAL.md).

## The log file

`sekiro_crashfix.log` is written next to `sekiro.exe`; you can delete it at any time. Each failed save adds a `SAVE FAILED` line, followed by `save job ended, cleaning up now (fixed order)`. Every 10 minutes a status line is written. The useful values are at the end:

```
... repaired=0 skipped=0 game_checks=0 | ... in_use_at_free=0 ... | failed_saves=3 fixed=3 gave_up=0
```

- `failed_saves`, `fixed`: saves that failed, and how many were handled in the right order. They should be equal.
- `in_use_at_free`: save data thrown away while still in use, which is the bug. It should stay at 0.
- `repaired`, `skipped`: memory damage caught by the safety net. They should stay at 0.

If the game ever crashes with the DLL installed, the log ends with an `=== EXCEPTION` report. Please attach the log to an issue.

**Verbose mode**, for bug reports: create an empty file named `sekiro_crashfix_verbose.txt` next to `sekiro.exe`. The log then also records every operation on the save files, with the Windows error code of each failure, and much more detail. Delete the file to go back to normal.

## Results

Tested on one PC (16 logical CPUs, Windows 11) that crashed every 5 to 19 minutes:

- version 1.0 (safety net only): several sessions of more than 2 hours, no crash;
- version 1.1 (short test sessions so far): every failed save handled in the right order (`fixed` = `failed_saves`), the bug never triggered (`in_use_at_free=0`), no crash.

Reports from other machines are welcome.

## Building

The DLL is written in C without the C runtime and needs only LLVM, not Visual Studio or the Windows SDK.

- Windows: install [LLVM](https://github.com/llvm/llvm-project/releases), then run `build\build.bat`.
- Linux / WSL / macOS: install `clang`, `lld` and `llvm`, then run `./build/build.sh`.

The result is `out/dinput8.dll`. Builds are reproducible: the same source and LLVM version give a byte-identical file (release 1.1.0: clang 22.1.2).

Tests: `tests\run_tests.bat` on Windows, `./tests/run_tests.sh` on Linux, WSL or macOS.

## How this was made

This fix was developed with the help of an LLM (Claude, by Anthropic). The analysis of the crash dumps, the reverse engineering of the game and the code of the DLL were done in a conversation with the model. I ran the game, collected the crash dumps and logs, and tested each version of the DLL in play. The results above come from those tests.

## Disclaimer

Not affiliated with FromSoftware, Activision or Valve. Use at your own risk. Backing up your save (`%AppData%\Sekiro`) from time to time is always a good idea.

License: MIT.

---

## En français

Une petite `dinput8.dll` qui corrige le crash aléatoire de **Sekiro** (Steam, 1.6.0.0) qui survient sur certains PC toutes les quelques minutes, souvent pendant les chargements, avec une erreur `0xc0000005` à l'offset `0x1aa564f`, `0x1aa566d` ou `0x1aa573b` dans l'Observateur d'événements.

**Installation :** copier `dinput8.dll` à côté de `sekiro.exe`, puis lancer le jeu depuis Steam. Le journal `sekiro_crashfix.log` doit indiquer `loading sekiro_crashfix 1.1.0-compat` puis `fix applied`. **Désinstallation :** supprimer le fichier.

**Cause :** le jeu sauvegarde en arrière-plan, souvent plusieurs fois par minute. Quand une sauvegarde échoue parce qu'un autre programme a le fichier ouvert, le jeu traite l'erreur dans le mauvais ordre : il jette les données de la sauvegarde alors que la tâche de sauvegarde n'est pas terminée. Quelques millisecondes plus tard, la tâche les touche une dernière fois ; cette mémoire appartient déjà au gestionnaire de mémoire du jeu, qui est endommagé, et le jeu plante un peu plus tard.

**Pourquoi seulement certains PC :** sur le PC de test, c'était Synology Drive Client, qui synchronise le dossier de sauvegarde : 3 sauvegardes sur 8 échouaient avec lui, 0 sur 23 sans lui. Tout outil de synchronisation ou de sauvegarde qui ouvre les fichiers de `%AppData%\Sekiro` peut le déclencher. **Contournement sans la DLL :** exclure `%AppData%\Sekiro` de ces programmes, ou les mettre en pause pendant le jeu.

**Version de compatibilité (branche `compat`) :** avec SekiroFPSUnlockAndMoreNative et SekiroTSR (DLSS) ensemble, l'image 3D reste noire (seuls les menus et le HUD s'affichent), quels que soient les réglages. Le mod FPS crée un périphérique Direct3D temporaire au démarrage pour lire quelques adresses de fonctions, puis le détruit ; SekiroTSR y déplace son DLSS et se retrouve sans image. Cette version empêche la création de ce périphérique temporaire : les deux mods fonctionnent (FPS débloqués et DLSS/DLAA). Seul le réglage de fréquence d'affichage du mod FPS en plein écran exclusif est désactivé.

**Ce que fait la DLL :** elle remet les choses dans le bon ordre (le jeu attend la fin de la tâche avant de jeter ses données), et garde un filet de sécurité qui empêche le crash dans tous les cas. Un fichier vide `sekiro_crashfix_verbose.txt` à côté de `sekiro.exe` active un journal détaillé pour les rapports de bug. Détails dans [docs/TECHNICAL.md](docs/TECHNICAL.md) (en anglais).

Ce correctif a été développé avec l'aide d'un LLM (Claude, d'Anthropic), qui a analysé les dumps, étudié le jeu et écrit le code. J'ai fourni les dumps et les journaux, et testé chaque version en jeu.
