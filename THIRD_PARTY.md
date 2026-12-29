# Third-party notices

KilnCode links to [libcurl](https://curl.se/libcurl/) under the [curl license](https://curl.se/docs/copyright.html).
On Linux, KilnCode uses OpenSSL via [libcrypto](https://www.openssl.org/) under the [Apache License 2.0](https://www.apache.org/licenses/LICENSE-2.0); on macOS, SHA-256 uses Apple's system CommonCrypto. The embedded TUI uses [FTXUI](https://github.com/ArthurSonzogni/FTXUI) and the loopback HTTP service uses [cpp-httplib](https://github.com/yhirose/cpp-httplib), both under the MIT terms below.

The project guidance adapts [dsh-osc](https://github.com/hewenyu/dsh-osc/tree/f00104f1bf19e85db56e4f15b3e174a8cca8ddb5). KilnCode includes [JSON for Modern C++](https://github.com/nlohmann/json) via system headers or pinned release headers. The MIT terms below apply to those components.

The embedded [context hints](config/model-context.json) derive from the [models.dev public catalog](https://models.dev/api.json) under the [MIT license](https://github.com/anomalyco/models.dev/blob/dev/LICENSE).
The [update script](tools/update-model-context.py) records the source SHA-256 and counts valid context windows from non-deprecated entries for each exact model ID. It keeps only strict majority values and flags any disagreement. These are suggestions for deployments whose actual limits may vary.

- models.dev · Copyright (c) 2025 models.dev
- [LibYAML 0.2.5](https://github.com/yaml/libyaml) · Copyright (c) 2017–2020 Ingy döt Net, 2006–2016 Kirill Simonov
- FTXUI · Copyright (c) 2019 Arthur Sonzogni.
- cpp-httplib · Copyright (c) 2017 yhirose
- dsh-osc · Copyright (c) 2026 hi_yueban
- JSON for Modern C++ · Copyright (c) 2013–2025 Niels Lohmann
- Number conversion · Copyright (c) 2009 Florian Loitsch
- UTF-8 decoding · Copyright (c) 2008–2009 Bjoern Hoehrmann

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
