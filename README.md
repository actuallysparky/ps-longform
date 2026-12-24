# PS Longform
I made this so I could stack up to ten PaulStretch layers in a single instance during a live set. I wanted to be able to catch a sound while I was playing and stay with it for a while. A note trails off, a bit of noise catches my ear, and I can turn that little bit of audio into a drone. Then I can keep playing over it, catch another bit, and experiment with what happens when the two sit together.

PS Longform is my independent fork of [PaulXStretch](https://www.sonosaurus.com/paulxstretch/). It runs as a standalone app or as a VST3 audio effect on Apple Silicon Macs.

## How this works
- **Capture** takes the last few seconds of incoming audio and stretches them into a loop. You can also **Load** a WAV or another audio file into a slot. In your DAW of choice, put the VST3 after whatever you want to capture. In the standalone, choose your input under **Audio setup**.
- All ten slots run together in one instance. Each has its own stretch, pitch, filters, fades, and level. Try pitching one loop down an octave and filtering the low end out of another. Give them a little time together and see what you hear.
- **Save** exports one loop and **Save all** exports the bank. Live captures also include a dry WAV. If you’re working in Live, saving the Set keeps the loops and controls with the plug-in instance.
- **Autosave** is new in 0.1.1. Switch it on before a set or a sound-design session, choose a folder and filename prefix, and PS Longform will save the loops that are there now and all the new sounds you capture or load, including captures you replace before you get to hear them. I like to keep the original sound and all the different stretches I make from it. Each new sound gets a source WAV and a numbered loop WAV. Every new processing revision gets another loop WAV. In Live mode, changes to each slot are grouped five seconds after its last edit. In Hold, you save a new revision when you press Reprocess.

For example, with the prefix `myfile`, the first capture in slot 2 produces `myfile - #2-1 - source.wav` and `myfile - #2-1 - loop.wav`. A processing revision gets `myfile - #2-2 - loop.wav` and keeps the same original. The next captured sound in that slot gets index 3. Small archive records alongside the WAVs link each stretch back to its source.

The Autosave destination and enabled state are remembered when you relaunch the standalone or reopen your saved Live Set. Numbering continues from the files already there, without overwriting them. Switching Autosave off lets the outstanding saves finish, including the last Live edits. Allow time for the saves to finish before closing your DAW. If a host closes while work is still pending, PS Longform can retry unfinished loops from their archived original audio the next time you resume Autosave. A recording interrupted before the source WAV is saved may be lost.

If a temporary recording goes missing, PS Longform can still save the other layers and controls with your Set. When the stretched audio is available, the affected slot opens as **Loop only**. You can play and export it. To reprocess it, load or capture a new original.

## A very big thank you
Thank you to **Nasca Octavian Paul**, who made the original [PaulStretch](https://hypermammut.sourceforge.net/paulstretch/), to **Xenakios**, who turned it into [PaulXStretch](https://xenakios.wordpress.com/paulxstretch-plugin/), and to **Jesse Chappell and Sonosaurus**, who have done so much to keep [PaulXStretch](https://github.com/essej/paulxstretch) alive and available. What a magnificent thing to give away. A tiny sound can turn into something I want to sit with for an hour. I’m genuinely grateful I got to build on that work and share this little offshoot with other people who like to do the same.

And a tip of the hat to **Blukač’s [Endless Processor](https://blukac.com/endless-processor.html)**, which inspired the idea of catching a sound and building it into layers while I keep playing.

A big thank-you to **ChatGPT (Codex)**, too, for helping me build, test, and document PS Longform. I couldn’t have done it without that help.

## Build
On an Apple Silicon Mac with macOS 11 or later, CMake and the Xcode command-line tools:
```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUniversalBinary=OFF
cmake --build build --target PSLongform PSLongformPlugin_VST3 --parallel
```
The build compiles FFTW 3.3.10 from the included official source archive, using ARM NEON on Apple Silicon. The app is in `build/PSLongform_artefacts/Release/` and the plug-in is in `build/PSLongformPlugin_artefacts/Release/VST3/`. For a locally built copy, put the VST3 bundle in `~/Library/Audio/Plug-Ins/VST3/` and rescan in your host.

## License
PS Longform is distributed under the [GNU GPLv3 with the inherited Section 7 exceptions](LICENSE). The fork adds live capture, a ten-slot loop mixer, and loop export to the upstream [PaulXStretch source](https://github.com/essej/paulxstretch/tree/b6175e904a445809b45b3a5ee8e18501055cd2ef). The initial PS Longform changes date to December 2026. See the [upstream README](UPSTREAM.md) for its original credits and dependency information.

FFTW is distributed under the GNU GPL. Its complete upstream 3.3.10 source archive is included at `deps/fftw/fftw-3.3.10.tar.gz`, and `release/build-ps-longform-fftw.sh` contains the build instructions used for the linked library. See [FFTW](https://www.fftw.org/).
