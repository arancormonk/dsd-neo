// SPDX-License-Identifier: GPL-3.0-or-later
//
// How many windows of a process are on the screen: osascript -l JavaScript tools/macos/windows_of.js <process id>

ObjC.import("CoreGraphics");

function run(args) {
    const list = $.CGWindowListCopyWindowInfo($.kCGWindowListOptionOnScreenOnly, $.kCGNullWindowID);
    const windows = ObjC.deepUnwrap(ObjC.castRefToObject(list));
    return windows.filter(w => w.kCGWindowOwnerPID === Number(args[0]) && w.kCGWindowLayer === 0).length;
}
