# Browser media dependencies

Pinned at 1.66.7 from the npm registry (no runtime CDN dependency):

- `mediabunny.mjs`: `mediabunny@1.66.7`, `dist/bundles/mediabunny.min.mjs`.
- `aac-encoder.mjs`: `@mediabunny/aac-encoder@1.66.7`,
  `dist/bundles/mediabunny-aac-encoder.min.mjs`. The two bare `mediabunny`
  import specifiers are changed to `./mediabunny.mjs` for standalone serving.

These bundles are MPL-2.0; see `MPL-2.0.txt`. Source, including readable
TypeScript, is in the corresponding npm source packages and the upstream
repository: https://github.com/Vanilagy/mediabunny/tree/58f25e184a75d9a83406c5d2e5c20d385aee325f .

The AAC extension contains an LGPL-2.1-or-later FFmpeg WASM encoder. Its license
texts are in `licenses/ffmpeg`; exact FFmpeg revision, corresponding source and
rebuild instructions are in `AAC-README.md`. The upstream encoder bridge/source
is at https://github.com/Vanilagy/mediabunny/tree/58f25e184a75d9a83406c5d2e5c20d385aee325f/packages/aac-encoder .
The encoder is loaded only when the browser lacks native AAC encoding.

To regenerate, `npm pack mediabunny@1.66.7` and
`npm pack @mediabunny/aac-encoder@1.66.7`, extract the files above, preserve the
license files and README, and replace the AAC bundle's bare import specifiers.
