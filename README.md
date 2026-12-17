# closedisc

Inspect, test and finalize optical discs from the macOS command line.

If a DVD+R burn is interrupted right at the end, all the data can be on the disc while Macs and DVD players still see it as empty. `closedisc` sends the missing "close" command so the disc becomes readable.

> **Experimental.** An early prototype closed one unfinished DVD+R, with one USB drive, on one Intel Mac running macOS 15. This version was rewritten since then: it sends the same close command, but has only closed simulated discs so far. `info`, `scan` and `verify` have been tested on that Mac. The code compiles for Apple Silicon but hasn't been run there. Reports are welcome.

## Commands

| Command | What it does |
| --- | --- |
| `closedisc info` | Shows the disc's type, whether it is closed, and what's on it |
| `closedisc scan` | Quick check for damage, reading up to 200 spots |
| `closedisc scan --full` | Reads the whole disc |
| `closedisc verify movie.iso` | Compares the disc with every byte of an image |
| `closedisc close` | Finalizes an unfinished DVD+R |
| `closedisc close --iso movie.iso` | Also compares samples with the image first; add `--full` to compare all of it |
| `closedisc drives` | Lists disc drives |

`info`, `scan` and `verify` never change the disc. All commands unmount it while they run, and macOS mounts it again afterwards.

## Rescuing a disc

1. Plug the drive directly into the Mac. USB hubs can cause dropouts.
2. Quit burning and player apps. With a video DVD, set System Settings → CDs & DVDs → "When you insert a video DVD" to Ignore, or DVD Player reopens whenever closedisc hands the disc back to macOS.
3. Run `closedisc info`. A disc that can be rescued says `NOT CLOSED`.
4. Run `closedisc close`, with `--iso` if you still have the image.

Closing is permanent. `closedisc` refuses if the recording stopped partway, if the disc has several tracks or sessions, if any tested spot can't be read, or if the image doesn't match. Without `--iso` it also refuses if the file system is missing or says there should be more data.

## Limits

- Closing works on single-layer DVD+R only.
- A quick scan can miss small areas of damage.
- Copy-protected areas can't be tested and are reported separately from damage.
- `info` lists the top-level files of ISO 9660 discs. Most DVDs have this; UDF-only discs show no file list.
- Audio CDs can't be tested. `scan` says so rather than calling them damaged.
- macOS blocks disc access for programs stored inside `Documents`, so install it elsewhere.

## Install

    brew install SebastianKumor/tap/closedisc

## Build from source

Needs Apple's Command Line Tools (`xcode-select --install`).

    make
    sudo make install

`make test` runs the logic against a simulated drive, so it needs no hardware.

## License

GPL-2.0-only. The finalize sequence follows `growisofs` from dvd+rw-tools by Andy Polyakov.
There is no warranty: use it at your own risk.
