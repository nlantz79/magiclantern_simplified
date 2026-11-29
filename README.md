> **Unofficial personal fork (nlantz79, branch `m50-nick`)**
>
> This is an unofficial, personal fork of Magic Lantern
> ([reticulatedpines/magiclantern_simplified](https://github.com/reticulatedpines/magiclantern_simplified)),
> used mainly for experiments on the Canon EOS M50 (firmware 1.1.0).
>
> - It is **not** endorsed by, affiliated with, or supported by the Magic Lantern team.
> - Changes in this fork may be **AI-assisted** and are experimental. Use at your own risk.
> - **Do not report bugs from this fork to the Magic Lantern team**, forum, or Discord.
>   Reproduce on an official build first.
> - Magic Lantern is licensed under the GPL (see `COPYING`); all original copyright
>   and credits (see `doc/CREDITS.txt`) remain with their authors.

Magic Lantern
=============

Magic Lantern (ML) is a software enhancement that offers increased
functionality to the excellent Canon DSLR cameras.
  
It's an open framework, licensed under GPL, for developing extensions to the
official firmware.

Magic Lantern is not a *hack*, or a modified firmware, **it is an
independent program that runs alongside Canon's own software**. 
Each time you start your camera, Magic Lantern is loaded from your memory
card. Our only modification was to enable the ability to run software
from the memory card.

ML is being developed by photo and video enthusiasts, adding
functionality such as: HDR images and video, timelapse, motion
detection, focus assist tools, manual audio controls much more.

For more details on Magic Lantern please see [http://www.magiclantern.fm/](http://www.magiclantern.fm/)

There is a sibling repo for our patched version of Qemu that adds support
for emulating camera ROMs. This allows testing without access to a physical
camera, and automating tests across a suite of cameras.  
https://github.com/reticulatedpines/qemu-eos  
https://github.com/reticulatedpines/qemu-eos/tree/qemu-eos-v4.2.1 (current ML team supported branch)
