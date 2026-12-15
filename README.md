# VitaShell (fast VPK install fork)

> **This is a fork of [TheOfficialFloW/VitaShell](https://github.com/TheOfficialFloW/VitaShell) 2.02 with
> much faster package installs.** Installing a VPK with hundreds or thousands of files went from many
> minutes to well under a minute on the same card; nothing about what gets installed changes.
> Everything else is upstream VitaShell. The changes, measurements and tests are described in
> **[PERFORMANCE.md](PERFORMANCE.md)**; the work lives on the `perf/vpk-install` branch.
> Part of the [VitaWorks](https://github.com/Buyukcaglar/VitaWorks) project.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/install-time-dark.svg">
  <img alt="VPK install time: mixed 565.8 s with VitaShell 2.02 vs 33.7 s with this fork; many_small did not finish in 671 s vs 107.8 s" src="docs/install-time-light.svg">
</picture>

| What changed | Effect |
|---|---|
| One-pass archive extraction (instead of re-scanning the zip for every file) | 605-file VPK: 565.8 s → 33.7 s |
| Writer thread (decompression overlaps card writes) | extract phase up to 21% faster |
| One-pass extended-permissions check | half the reading before extraction on file-browser installs |
| 50 ms promote polling (instead of Sony's 1 s) | 0.2–0.8 s less on every install |

For installs with many folders, add the [vwmkdir](https://github.com/Buyukcaglar/vwmkdir) kernel
plugin (firmware 3.65): it makes exFAT folder creation 12× faster.

---

# VitaShell

VitaShell is an alternative replacement of the PS Vita's LiveArea. It offers you a file manager, package installer, built-in FTP and much more.
This homebrew was an entry of the Revitalize PS Vita homebrew competition and won the first prize. HENkaku's molecularShell is also based on VitaShell.

## Changelog
See [CHANGELOG.md](CHANGELOG.md)

## How to use an USB flash drive as Memory Card on a PS TV
- Format your USB flash drive as exFAT or FAT32.
- Launch VitaShell and press `▲` in the `home` section.
- Select `Mount uma0:` and attach your USB flash drive. You can now copy stuff from/to your USB stick.
- Once `uma0:` is listed under the partitions, press `▲` again and choose `Mount USB ux0:`. This will copy important apps like VitaShell, molecularShell, and other files.
- Your USB flash drive is now acting as a Memory Card.
- To sync all your apps on your USB flash drive, press `▲` and choose `Refresh livearea`. This will NOT refresh PSP games.
- If you wish to revert the patch, press `▲` and select `Umount USB ux0:`.
- Note that this patch is only temporary and you need to redo the procedure everytime you launch your PS TV.

## Customization
You can customize those files:

| File                   | Note                        |
| ---------------------- | --------------------------- |
| colors.txt             | All colors adjustable       |
| archive_icon.png       | Archive icon                |
| audio_icon.png         | Audio icon                  |
| battery.png            | Battery border icon         |
| battery_bar_charge.png | Charging battery bar        |
| battery_bar_green.png  | Green battery bar           |
| battery_bar_red.png    | Red battery bar             |
| bg_audioplayer.png     | Background for audio player |
| bg_browser.png         | Background for file browser |
| bg_hexeditor.png       | Background for hex editor   |
| bg_photoviewer.png     | Background for photo viewer |
| bg_texteditor.png      | Background for text editor  |
| context.png            | Context menu image (Can be any size. Suggestion: It will look great if you add alpha channel to your image)  |
| context_more.png       | Context menu more image (Can be any size. Suggestion: It will look great if you add alpha channel to your image)  |
| cover.png              | Default album cover         |
| dialog.png             | Dialog menu image (Can be any size. This image file will be stretched by VitaShell to fit the dialog box. Suggestion: Don't use motives, as it will not look good with wrong proportion)  |
| fastforward.png        | Fastforward icon            |
| fastrewind.png         | Fastrewind icon             |
| file_icon.png          | File icon                   |
| folder_icon.png        | Folder icon                 |
| ftp.png                | FTP icon                    |
| image_icon.png         | Image icon                  |
| pause.png              | Pause icon                  |
| play.png               | Play icon                   |
| settings.png           | Settings icon               |
| sfo_icon.png           | SFO icon                    |
| text_icon.png          | Text icon                   |
| wallpaper.png          | Wallpaper                   |

**Fork notes:** this fork is built without the network updater (the original one would offer the official
release and replace the fork). Build with `-DNETWORK_UPDATE=ON` to include it; this works only for the title
`VITASHELL`. A build under another title ID keeps its settings, themes and language files in
`ux0:data/<TITLEID>/` in place of `ux0:VitaShell/`.

**Theme setting:** VitaShell will load the theme that is set in `ux0:VitaShell/theme/theme.txt` (`THEME_NAME = "YOUR_THEME_NAME"`)

**General info:** You don't need to have all these files in your custom theme, if one of them is missing, the default image file will be loaded instead.

**Dialog and context image:** If these files are not available, the colors `DIALOG_BG_COLOR` and `CONTEXT_MENU_COLOR` from `colors.txt` will be used instead.

## Multi-language
Put your language file at `ux0:VitaShell/language/x.txt`, where the file must be UTF-8 encoded and `x` is one of the language listed below:

- japanese
- english_us
- french
- spanish
- german
- italian
- dutch
- portuguese
- russian
- korean
- chinese_t
- chinese_s
- finnish
- swedish
- danish
- norwegian
- polish
- portuguese_br
- turkish

VitaShell does automatically load the language that matches to the current system language.
If your system language is for example french, it will load from `ux0:VitaShell/language/french.txt`.

Languages files are available in the `l10n` folder of this repository.

## Building
Install [vitasdk](https://github.com/vitasdk) and build VitaShell using:

```
mkdir build && cd build && cmake .. && make
```

## Credits
* Team Molecule for HENkaku
* xerpi for ftpvitalib and vita2dlib
* wololo for the Revitalize contest
* sakya for Lightmp3
* Everybody who contributed on vitasdk
