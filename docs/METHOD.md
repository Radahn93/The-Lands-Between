# Make it your own: the method behind The Lands Between

English | [简体中文](METHOD.zh-CN.md)

This project solves one problem on one computer. Your computer, controller or driver is probably a different one, so the
finished kext may be of little use to you. How it was found and built is of use, and that is what this guide is for: to
take the method and make a kext of your own.

- **This guide**: how to do it on your machine.
- [DEVELOPMENT.md](DEVELOPMENT.md): what we did on ours, round by round, with all the evidence.
- [DESIGN.md](DESIGN.md): how the finished driver works.

## Contents

1. [What belongs to this computer, and what does not](#1-what-belongs-to-this-computer-and-what-does-not)
2. [The idea: look for the broken assumption](#2-the-idea-look-for-the-broken-assumption)
3. [Step by step](#3-step-by-step)
4. [Your own kext from this repository](#4-your-own-kext-from-this-repository)
5. [Wrong turns](#5-wrong-turns)
6. [Working with an AI](#6-working-with-an-ai)
7. [Sheet for one test round](#7-sheet-for-one-test-round)
8. [Pass it on](#8-pass-it-on)

## 1. What belongs to this computer, and what does not

Everything here was measured on one Intel NUC8i5BEK with one Samsung X5 and one notebook. Do not copy these results, look
for your own values:

| Found here | Why it is special | What to look at on yours |
|---|---|---|
| PCIe adapter 7 never becomes active | the single-port JHL6340 has only PCI devices 0, 1 and 2 behind its upstream bridge | which PCI devices exist, and which ones Apple's driver waits for |
| the NHI's port number and highest HopID are missing | the NUC8's DROM marks adapter 5 as disabled | which entries your DROM disables |
| after power-on the firmware needs about 0.8 s with a device attached | controller firmware 33.0 and this SSD | the time between the handshake and the first answer, in the log |
| leaving out useless steps per frame raises sending from 10.9 to 14.7 Gb/s | most of them are useless only because macOS has no IOMMU here (`DisableIoMapper` in the OpenCore configuration) | a kernel profile of your own machine |
| PCIe hot-plug worked before the kext existed | an SSDT and an ACPI patch for root port RP05 | whether yours works without any kext |

What does not depend on the computer: getting Apple's drivers out of the kernel collection, finding the one function all
traffic passes, translating instead of replacing, switching off when something does not fit, one question per test round, and
testing the decisions in user space.

## 2. The idea: look for the broken assumption

Apple's drivers are not broken. They were written for Macs, and on other hardware one of their assumptions is wrong. The
driver then waits, gives up or does useless work, usually without saying why. So the question is not "how do I replace this
driver?" but **"what does it take for granted, and where can I make that true with the least change?"**

All major problems of this project had that form:

| Apple takes for granted | What was visible | How the cause was found | Smallest change that makes it true |
|---|---|---|---|
| macOS itself manages the connections | 8 packets sent, 0 received | Linux: this firmware answers only after `DRIVER_READY` | send that command before Apple's first read |
| every PCIe adapter has a PCI bridge | the device works, but its details vanish from System Information | log-only hooks on Apple's scan counters, then the code of the function that never returned | report the adapter without a bridge as unused |
| sleep starts with the GO2SX signal | going to sleep takes 11 s | 116 unanswered requests in the log, and the opposite order in Linux | hold the signal until the firmware is unloaded |
| the controller answers right after power-on | after a restart with a device attached nothing appears | time stamps: the firmware was ready 75 ms too late | try again, for a certain time instead of a certain number of tries |
| there is an IOMMU | sending stops at 10.9 Gb/s while the controller waits for the CPU | kernel samples while data was flowing | keep the DMA object instead of rebuilding it for every frame |

The second half of the idea is **translate, don't take over**. Where two sides both believe they are in charge, here macOS
and Intel's firmware, stand between them and let each keep its belief. That needs far less code than a driver of your own,
and everything you leave alone keeps working.

## 3. Step by step

### Step 1: a way back

Before the first experiment:

- a USB stick with an EFI that is known to boot, tested once;
- a boot argument that switches your kext off, and `LiluAPI::AllowNormal` so that it does not start in Safe Mode;
- a backup of the EFI before every change, with date and version in the folder name.

A kernel panic is then an inconvenience. Never write to the controller's flash memory in experiments: there is no way back
from that.

### Step 2: is a kext the right tool?

1. Does the hardware work on the same computer under Linux or Windows? If not, look at firmware, BIOS settings and cables first.
2. Does Apple's driver load and find the device? If not, the answer is usually in ACPI, device properties or a device ID, and
   no code is needed.
3. Does the driver run and then stop somewhere? That is the case this method is for.
4. Is there a second source for how the hardware wants to be treated, such as a Linux driver or a specification? Without one
   you can still find out what Apple expects, but hardly what the hardware expects.

### Step 3: find exactly where it stops

```bash
kmutil showloaded --list-only | grep -i thunderbolt        # is the driver loaded?
ioreg -lw0 -r -c IOThunderboltController                   # which objects exist, which are missing?
system_profiler SPThunderboltDataType                      # what does macOS make of it?
log show --last boot --predicate 'sender == "IOThunderboltFamily"'
```

Look for the last thing that worked and the first thing that is missing, and for counters: *8 sent, 0 received* said more than
any log line. If you can, compare with a working case, such as a real Mac, an older macOS or the same action without a device.

**Done when** you can say in one sentence: "It creates A, then does B and never gets C."

### Step 4: read Apple's code

Since macOS 11 the drivers exist only inside the kernel collection. Take yours out:

```bash
KC=/System/Library/KernelCollections/BootKernelExtensions.kc
python3 tools/kcinfo.py $KC Thunderbolt | grep ENTRY       # bundle ids that contain this word
mkdir -p ~/re
python3 tools/kcextract.py $KC ~/re com.apple.iokit.IOThunderboltFamily
otool -tV ~/re/IOThunderboltFamily.macho | c++filt > ~/re/IOThunderboltFamily.s
```

The result opens in Ghidra as well and has Apple's C++ names. The tool handles the x86_64 **boot** collection (used with 15.8.3
and 26.7.5), not `SystemKernelExtensions.kc`.

Do not read everything. Start at the thing that is missing and go backwards: who creates it, what has to succeed before that,
what does that read or wait for? Strings and symbol names lead the way. Here the path had three stations: no root switch →
`createRootSwitch()` → one synchronous read that nobody answered.

**Done when** you know the function that stops, and what it waits for.

### Step 5: read the other side

Look in Linux, or in a specification, for what the hardware expects, and write down the *order* of the steps as well. Two of
the five causes above were a matter of order. Take facts from there (numbers, sequences, waiting times), not code: Linux is under
the GPL.

### Step 6: choose the place

A good place for a hook:

- **everything passes it**, so one or two hooks are enough. Go from the many functions that build something to the one that all of them call;
- **both sides are visible there**: Apple's object and the finished data;
- **it has a symbol**, so it can be found by name, without fixed addresses or structure offsets;
- **there is a harmless result** Apple's code already knows, for the case that you want to swallow something. Here:
  `kIOReturnAborted` makes Apple recycle a received frame without looking at it.

Read the function's arguments *and* its return type in the disassembly, and look at who calls it. Our search for an IOMMU
was first hooked in a function that the code in question never calls.

### Step 7: write down what you expect

Before the first start, one line per assumption: what you believe, what you will see if it is true, and what you do if it is
not. [Ours](DEVELOPMENT.md#8-hypotheses-before-the-first-boot) had six lines. An assumption nobody can refute is not worth a restart.

### Step 8: watch first, then change

The first version only counts and logs. It shows whether the hooks are reached at all, and it gives you the numbers "before".
Only then change something:

- one question per round, one change per round;
- if a symbol is missing or a value is unexpected, do nothing and let macOS go on as if the kext were not there;
- log what you let through, not only what you stop;
- save everything of a round with one command ([`tools/collect.sh`](../tools/collect.sh)), also when it went well.

### Step 9: test without the hardware

Put the decisions (what is done with this packet?) into functions that need no kernel. [`tests/stub.h`](../tests/stub.h) replaces the
few kernel functions, and `tests/run.sh` runs the real source files in user space in seconds. Every mistake you find becomes a
check. This cannot show how the hardware reacts, but it finds the hang, the double completion and the full table before
they cost you a restart.

### Step 10: check it like a stranger

- Compare every hook's signature with the binary once more, for **every** macOS version you allow. 15.8.3 and 26.7.5 carry the
  same driver version number and different code.
- Have it reviewed by someone who did not write it. In our case that found a register write that reached the hardware, and six
  rare timing problems in the networking code.
- Speed: measure where the time goes first, then switch every change on and off by itself while data is flowing.
- Say what you did not test.

## 4. Your own kext from this repository

### Where to start

| Your case | Start with |
|---|---|
| Alpine Ridge on another board | Nothing to write. Install TBICMBridge, boot with `-tbxdiag`, run `tools/collect.sh` and compare with [section 1](#1-what-belongs-to-this-computer-and-what-does-not). |
| another controller with Intel's firmware connection manager, such as Titan Ridge | This source. Adding the device ID in `isAlpineRidgeNHI()` (`tbx_protocol.hpp`) is **not** enough: the answer to `DRIVER_READY` has a different layout, and Linux has its own functions for events and approval as well (`icm_tr_*` in `icm.c`). Also check which NHI class macOS uses for your controller, because the sleep hooks belong to `AppleThunderboltNHIType3`. We have not tried this. |
| any other Apple driver | [`examples/MyWatch`](../examples/MyWatch/MyWatch.cpp), below. |

### A first kext that only watches

[`MyWatch.cpp`](../examples/MyWatch/MyWatch.cpp) is less than 100 lines long: it counts the calls of one Apple function and publishes the
number in the IORegistry. In a fresh copy of this repository:

```bash
mkdir MyWatch
cp examples/MyWatch/MyWatch.cpp MyWatch/
sed 's/org\.tbx\.TBICMBridge/com.example.MyWatch/g; s/TBICMBridge/MyWatch/g' TBICMBridge/Info.plist > MyWatch/Info.plist
sed -i '' -e 's/^PRODUCT=.*/PRODUCT=MyWatch/' -e 's/^BUNDLE_ID=.*/BUNDLE_ID=com.example.MyWatch/' \
          -e 's/^VERSION=.*/VERSION=0.1.0/' -e 's/^for f in .*/for f in "$SRC"\/*.cpp "$PLUGIN_START"; do/' build.sh
./build.sh
```

`build/MyWatch.kext` goes into OpenCore right after Lilu, like [TBICMBridge](../README.md#install). Take TBICMBridge out while you
try it. After the restart:

```bash
ioreg -lw0 -r -d 1 -c IOThunderboltController | grep MyWatch
```

State of this example: it builds, and every symbol it needs exists in macOS 15.8.3 and 26.7.5. **It has not been started on
hardware yet**, so have the USB stick from step 1 ready.

Then make it yours: your bundle ID instead of `com.example`, the driver's bundle ID and path, the symbols, the function types,
your own boot arguments and property names, and in `PluginConfiguration` only the macOS versions you have checked.

### What you can reuse

| Part | Use it for |
|---|---|
| `build.sh` | any Lilu plugin, without an Xcode project; also checks the version rules that made our very first build fail to load |
| `tools/kcinfo.py`, `tools/kcextract.py` | any kext in the x86_64 boot kernel collection |
| `tools/check26.py` | are all symbols there in this macOS version? Change the names of the drivers, the source file and the class |
| `tools/collect.sh` | one command per test round; change the class names |
| `tests/stub.h`, `tests/run.sh` | running kernel code in user space |
| `TBICMBridge/tbx_xlate.cpp` | a pattern for "keep writes away from the hardware, but let the driver read them back" |

### Licences

The code here is under the [BSD 3-Clause licence](../LICENSE): use it, change it and publish it, also under another name, as long as
the copyright notice and the licence text stay with the parts you take. Add your own name next to it. Do not publish what
`kcextract.py` or a decompiler gives you: that is Apple's code. Names, addresses and a description in your own words are
enough for others to follow.

## 5. Wrong turns

The ones that cost the most time, so that you can save it:

| What we thought | What it was | What to do instead |
|---|---|---|
| the answer must name the port we asked for | it names the port of the one who answers | print one real answer next to its request before writing the comparison |
| the other computer is slow, or packets are lost | our side was the limit: the send queue was always full | first find out which side waits |
| Apple's register reads take the time | copying, locks, the IOMMU search and DMA objects did | take kernel samples, do not guess |
| remembering the missing IOMMU gains nothing | the hook was in a function that is never called there; in the right place it gained 1.4 Gb/s | count the calls of a hook before believing "no effect" |
| five retries are enough | macOS 26 waits half as long per try, so five tries were only half the time | set limits in time, not in number |
| a counter for exceptions is enough | it hid a write that should not have reached the hardware | log every exception with its address |
| same version number, same code | different binary, one function with a new argument | compare the code for every macOS version |

The details are in [DEVELOPMENT.md](DEVELOPMENT.md#9-test-rounds-on-hardware).

## 6. Working with an AI

This project was made by one person and an AI (Claude). The person chose the direction, owned the machine and tested every build on it; the
AI read the binaries, wrote the code and the documents, and did the audits. You do not have to work this way, but if you do,
this helped:

- **Set the direction yourself, in one sentence.** Two ideas decided this project: to translate between the two managers so that neither
  replaces the other, and to cut the controller's power once Apple's drivers have stopped by themselves, as on a Mac. The second one came after nine rounds of
  comparing registers had found nothing. Finding the functions for it was work for the AI; asking the question was not.
- **Give it data, not descriptions.** The folder from `collect.sh` instead of "it still doesn't work".
- **Ask for the place.** "Which function, in which macOS version, shows that?" An answer without a place is a guess, however certain
  it sounds. Round 19 was such a guess and gained nothing.
- **Ask for the prediction first.** What will we see if this is right, and what if it is wrong?
- **Have the work checked separately**, by a person or in a new session that only gets the code and not the reasoning.
- **Keep a written record**: every round, every build's checksum, every rejected idea with its reason. Conversations end; the
  next one starts from this file. Ours became [DEVELOPMENT.md](DEVELOPMENT.md).
- **The decision to boot stays with you.** The AI cannot see the screen or pull the cable, and it is your data on the disk.

## 7. Sheet for one test round

Copy it, fill in the first half before the restart and the second half after it:

```
Round:            Date:
Build:            version, checksum of the binary
macOS:            version and build number
Changed:          one thing
Question:         one question
If I am right:    what I will see, and where
If I am wrong:    what I will see, and what I do then
--- after the restart ---
Steps:            cold boot / plug in / unplug / sleep and wake / restart with the device
Seen:             numbers and log lines, not impressions
Folder:           output of tools/collect.sh
Answer:           yes / no / not decided, and why
Next:
```

"Not decided" is a proper result. It means that the next round needs a better question or more logging, not another change.

## 8. Pass it on

If you find out something with this method, on any hardware, publish it: what it was, how you saw it, what you ruled out and
on which machine. Failed attempts are worth as much as the others. You are welcome to open an
[issue](https://github.com/Radahn93/The-Lands-Between/issues) here and link to your project, in English or Chinese.

Look through logs and reports first. They contain identifiers of your hardware, such as UUIDs and controller IDs; see
[CONTRIBUTING.md](../CONTRIBUTING.md#reporting-a-problem).
