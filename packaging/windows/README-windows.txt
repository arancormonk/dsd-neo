DSD-neo for Windows
===================

Unpack the whole ZIP into a folder of your choice first. Neither program runs
from inside the ZIP.

Which program to start
- bin\dsd-neo-gui.exe : the desktop window. Double-click this one.
- bin\dsd-neo.exe     : the same decoder for a terminal (Command Prompt,
                        PowerShell or Windows Terminal), with every option.
                        "bin\dsd-neo.exe -h" lists them.

A double-click on dsd-neo.exe opens the window too, after a console shows for a
moment. "bin\dsd-neo.exe --interactive-setup" asks the first-run questions in
the terminal instead.

Both programs use the same saved systems and scan lists: "bin\dsd-neo.exe
--systems" lists them in the terminal and starts one. They are in
%APPDATA%\dsd-neo, keys included: never attach its folders to a report.

The window needs Windows 10 version 1809 or later, 64-bit. It works without a
graphics card, for example in a virtual machine: Windows then draws it with the
processor.

Contents
- bin\               : both programs, SoapySDRUtil.exe and the libraries they use
- bin\plugins, bin\qml : Qt's parts for the window; keep them where they are
- lib\SoapySDR\      : the SoapySDR modules for Airspy and HackRF receivers
- share\doc\dsd-neo\ : licenses and third-party notices. The window lists them
                       on its Licenses screen.

Receivers
- An RTL-SDR dongle needs the WinUSB driver, which you install once with Zadig
  (https://zadig.akeo.ie/). An Airspy normally needs nothing.
- "bin\SoapySDRUtil.exe --info" lists the SoapySDR modules that were found.

Windows may warn about programs from the Internet the first time: choose
"More info", then "Run anyway".

To remove DSD-neo, delete the folder. Settings and what the window saved stay
in your Windows user folder, under AppData.

Licensing
DSD-neo is GPL-3.0-or-later. It includes third-party components under their own
licenses, Qt among them, used under the GNU LGPL version 3. Where Qt's source
code is: share\doc\dsd-neo\licenses\Qt-SOURCE.txt.
- DSD-neo:    https://github.com/arancormonk/dsd-neo
- mbelib-neo: https://github.com/arancormonk/mbelib-neo
