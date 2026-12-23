# FOS Cast

Shows the screen of phones and computers on FOS TV, and plays the music of Apple devices.

**iPhone, iPad and Mac** connect with AirPlay. The receiver is [UxPlay](https://github.com/FDH2/UxPlay), used unmodified. This app starts it, decodes the video with the hardware of the Raspberry Pi and hands pictures and sound to FOS TV.

- Choose *FOS TV* under *Screen Mirroring* in the Control Centre. Both have to be in the same network.
- A new device has to enter the four digits that the TV shows. After that it is known.
- The TV can always be found, and the picture opens by itself. A film only ends once the device shows something. To be found only while the app is open, switch off *Settings > General > FOS Cast Always On*.
- Films with copy protection (Netflix, Apple TV+ and others) stay black. That is decided by the sending device.

**Android and Windows** connect with Miracast (Wi-Fi Display). The receiver is a part of this app, and FOS TV makes the Wi-Fi Direct connection. It is new and was tested with a simulated device only.

- Choose *Smart View*, *Mirror* or *Cast* on the phone, or press the Windows key and K. In the menus the TV listens for two seconds in eight, so it can take a moment to appear; with FOS Cast open it is quicker. The home network is not needed.
- FOS TV asks before it lets a device in. OK allows it, Back refuses.
- Pictures have up to 1920x1080 with 30 frames a second. Copy protection (HDCP) is not supported, so protected films do not play.
- Google Pixel phones have no Miracast and cannot connect.

An app for [FOS TV](https://github.com/ferdisahin/fos-tv) 0.9.10 or later. [How apps work](https://github.com/ferdisahin/fos-tv/blob/main/docs/apps.md).

## Build

It needs Docker on a machine with arm64, the `sdk` folder of FOS TV and the source of UxPlay at the commit in `UXPLAY_VERSION`.

```
docker build -t fos-cast-build .
docker run --rm -v "$PWD:/a" -v "$PWD/../fos-tv/sdk:/sdk:ro" -v "$PWD/../UxPlay:/UxPlay:ro" -w /a fos-cast-build make SDK=/sdk UXPLAY=/UxPlay build/system.img
```

`/usr/share/doc` in the image has the licences of the libraries, and `PACKAGES` there names the source package and version of each, which Debian keeps at [snapshot.debian.org](https://snapshot.debian.org). FFmpeg is built from the source package of Debian with three decoders only.

## Files

| File | |
| --- | --- |
| `main.c` | Starts UxPlay, reads what it says, and speaks with FOS |
| `miracast.c` | The receiver for Android and Windows |
| `video.c` | Hands decoded pictures to FOS without copying them |
| `audio.c` | Hands the sound to FOS |
| `bundle.py` | Collects the system of the app |

## Licence

GPL-3.0, like UxPlay. AirPlay, iPhone, iPad and Mac are trademarks of Apple Inc., which has nothing to do with this project. UxPlay describes the legal position of its FairPlay part in its own README.
