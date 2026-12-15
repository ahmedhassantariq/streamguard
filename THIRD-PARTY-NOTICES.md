# StreamGuard licence and third-party notices

StreamGuard is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 2 of the License, or (at your option) any later
version. The full text is in `LICENSE`.

Copyright (C) 2026 The StreamGuard authors.

StreamGuard is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. Automatic filtering is best-effort: speech recognition can
miss words or flag the wrong ones.

Source code: https://github.com/ahmedhassantariq/streamguard

## Libraries StreamGuard uses

| Component | Licence | How it is used |
|---|---|---|
| OBS Studio (libobs, obs-frontend-api) | GPL-2.0-or-later | Linked at run time; supplied by your OBS installation. |
| FFmpeg (libavcodec, libavformat, libavutil, libswresample, libswscale) | LGPL-2.1-or-later / GPL-2.0-or-later as built by OBS | Linked at run time; supplied by your OBS installation. |
| Qt 6 | LGPL-3.0 | Linked at run time; supplied by your OBS installation. |
| libcurl | curl licence (MIT-style) | Linked at run time; supplied by your OBS installation. Used only to download speech models. |
| whisper.cpp and ggml (speech-recognition build only) | MIT | Compiled into `streamguard.dll`. Notice below. |

## Speech models

Speech models are not included. When you choose **Download** in the plugin's
settings, it fetches the whisper.cpp conversions of OpenAI's Whisper models
from `huggingface.co/ggerganov/whisper.cpp` and checks each file's checksum.
The Whisper models are released by OpenAI under the MIT licence
(Copyright (c) 2022 OpenAI). Audio is processed on your computer and is not
sent anywhere.

## whisper.cpp / ggml — MIT licence

```
MIT License

Copyright (c) 2023-2024 The ggml authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
