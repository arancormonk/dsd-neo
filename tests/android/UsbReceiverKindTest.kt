// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

private val AIRSPY = 0x1d50 to 0x60a1
private val RTL_2832 = 0x0bda to 0x2832
private val RTL_2838 = 0x0bda to 0x2838
private val HUB = 0x1d6b to 0x0002
private val KEYBOARD = 0x046d to 0xc31c
// The Airspy's vendor with another product, and another vendor with the Airspy's product: neither is a receiver.
private val AIRSPY_VENDOR_ONLY = 0x1d50 to 0x5678
private val AIRSPY_PRODUCT_ONLY = 0x1234 to 0x60a1

private fun expectKind(want: String, devices: List<Pair<Int, Int>>, what: String) {
    val got = UsbReceiverKind.attachedKind(devices)
    check(got == want) { "$what: expected \"$want\", got \"$got\"" }
}

private fun airspyBesideUnrelatedDevicesIsAirspy() {
    // An Airspy behind a hub, with a keyboard on the same hub: the hub and keyboard are not RTL-SDRs.
    expectKind(UsbReceiverKind.AIRSPY, listOf(HUB, AIRSPY, KEYBOARD), "Airspy and unrelated devices")
    expectKind(UsbReceiverKind.AIRSPY, listOf(AIRSPY, AIRSPY_VENDOR_ONLY, AIRSPY_PRODUCT_ONLY), "Airspy and look-alikes")
}

private fun twoRtlDonglesAreUsb() {
    expectKind(UsbReceiverKind.RTL, listOf(RTL_2832, RTL_2838), "two RTL dongles")
    expectKind(UsbReceiverKind.RTL, listOf(RTL_2832, RTL_2832, HUB), "two of one RTL model and a hub")
}

private fun rtlAndAirspyAreBoth() {
    expectKind(UsbReceiverKind.BOTH, listOf(RTL_2832, AIRSPY), "RTL and Airspy")
    expectKind(UsbReceiverKind.BOTH, listOf(HUB, AIRSPY, RTL_2838, AIRSPY), "RTL, two Airspys and a hub")
}

private fun nothingKnownIsEmpty() {
    expectKind("", emptyList(), "an empty bus")
    expectKind("", listOf(HUB, KEYBOARD, AIRSPY_VENDOR_ONLY, AIRSPY_PRODUCT_ONLY), "only unrelated devices")
}

private fun classificationMatchesTheAccessRequest() {
    check(UsbReceiverKind.isKnown(AIRSPY.first, AIRSPY.second)) { "the Airspy is a receiver" }
    check(UsbReceiverKind.isKnown(RTL_2832.first, RTL_2832.second)) { "the RTL2832U is a receiver" }
    check(!UsbReceiverKind.isKnown(HUB.first, HUB.second)) { "a hub is not a receiver" }
    check(UsbReceiverKind.sourceOf(AIRSPY.first, AIRSPY.second) == "airspy") { "an Airspy starts as airspy" }
    check(UsbReceiverKind.sourceOf(RTL_2838.first, RTL_2838.second) == "usb") { "an RTL dongle starts as usb" }
}

private fun aLabelBelongsToItsKindOfReceiver() {
    val label = "RTL2838UHIDIR 0bda:2838"
    check(UsbReceiverKind.labelFor("usb", "usb", label) == label) { "the connected RTL labels an RTL start" }
    check(UsbReceiverKind.labelFor("airspy", "usb", label) == null) { "an RTL label never labels an Airspy start" }
    check(UsbReceiverKind.labelFor("usb", "", label) == null) { "no connection, no label" }
    check(UsbReceiverKind.labelFor("usb", "usb", null) == null) { "nothing opened yet, no label" }
}

// #782: the receiver a start takes is read from its arguments as the engine reads "-i" (opts.h rtl/airspy specs).
private fun aStartsReceiverComesFromItsInput() {
    fun of(vararg args: String) = UsbReceiverKind.sourceOfArgs(arrayOf(*args))
    check(of("-i", "rtl:0:851.0125M:0:0:24") == "usb" && of("-i", "rtl") == "usb") { "an RTL-SDR spec" }
    check(of("-i", "airspy:26a464dc:0:0:0", "--airspy-serial", "26A464DC") == "airspy" && of("-iairspy") == "airspy") {
        "an Airspy spec, separate or attached"
    }
    check(of("-i", "rtltcp:127.0.0.1:1234") == "" && of("-i", "rtlx") == "" && of("-i", "udp:0.0.0.0:7355") == "") {
        "rtl_tcp and other inputs take no USB receiver"
    }
    check(of("-i", "rtl:0", "-i", "rtltcp:10.0.0.2:1234") == "" && of("-i", "rtltcp:h:1", "-i", "rtl:0") == "usb") {
        "the last -i wins"
    }
    check(of("-i") == "" && of() == "" && of("--", "-i", "rtl:0") == "") { "no input, or none before --" }
}

// #782 gate r1 G4: another option's operand is never an input, as the engine's parser reads it: the long-option pass
// (src/runtime/cli/compact.c) takes long options and their values out first, then getopt reads the short options.
private fun anotherOptionsOperandIsNoInput() {
    fun of(vararg args: String) = UsbReceiverKind.sourceOfArgs(arrayOf(*args))
    check(of("-i", "rtltcp:127.0.0.1:1234", "--api-token", "-irtl") == "") { "an API token that reads like -i" }
    check(of("-i", "rtltcp:h:1", "--api-token-file", "-iairspy") == "") { "a token file that reads like -i" }
    check(of("--api-token=-irtl", "-i", "udp:0.0.0.0:7355") == "") { "a token attached with =" }
    check(of("-i", "udp:0.0.0.0:7355", "--frame-log", "-irtl") == "") { "a long option's value, whatever it reads like" }
    check(of("-i", "udp:0.0.0.0:7355", "--iq-capture", "-irtl") == "") { "a value taken whatever it starts with" }
    check(of("--rtl-udp-control", "-irtl") == "") { "a port is taken whatever it starts with (#931), never as -i" }
    check(of("--rtl-udp-control", "6020", "-i", "rtl") == "usb") { "and a real port leaves the -i after it alone" }
    check(of("--config", "-irtl") == "usb") { "--config takes no value that starts with '-'" }
    check(of("-i", "udp:0.0.0.0:7355", "-c", "-irtl") == "") { "a short option's separate value" }
    check(of("-i", "udp:0.0.0.0:7355", "-cirtl") == "") { "a short option's attached value" }
    check(of("-qirtl") == "usb" && of("-qi", "airspy") == "airspy") { "-i bundled behind options that take none" }
    check(of("-i", "rtl", "-o", "-i") == "usb") { "an -i that is another option's value names no input" }
    check(of("udp", "-i", "rtl") == "usb") { "getopt reads options past a bare argument" }
    check(of("-i", "rtl", "--no-such-option") == "" && of("-i", "rtl", "-c") == "") {
        "a start the engine's parser refuses opens no receiver"
    }
    // #708: a recording start's own options, as the Qt session arguments add them.
    check(
        of("-i", "rtl", "-7", "/data/Call recordings/s1", "--wav-journal", "/data/Call recordings/s1/journal.tsv", "-P",
            "--record-unknown-only") == "usb"
    ) { "a call recording start keeps its RTL-SDR" }
    // #756: the NFM max gap, separate or attached.
    check(
        of("-i", "rtl", "-P", "--analog-record-max-gap-ms", "2000") == "usb" &&
            of("-i", "rtl", "-P", "--analog-record-max-gap-ms=2000") == "usb"
    ) { "a start with the NFM max gap keeps its RTL-SDR" }
    // #668: the NFM pre-roll, separate or attached.
    check(
        of("-i", "rtl", "-P", "--analog-record-preroll-ms", "200") == "usb" &&
            of("-i", "rtl", "-P", "--analog-record-preroll-ms=200") == "usb"
    ) { "a start with the NFM pre-roll keeps its RTL-SDR" }
    // #668: the NFM rdio-scanner options' values are no input.
    check(
        of("-i", "rtl", "--rdio-analog-system-id", "9", "--rdio-analog-talkgroup", "-iudp") == "usb"
    ) { "a start with the NFM rdio-scanner options keeps its RTL-SDR" }
    check(of("-i", "udp:0.0.0.0:7355", "--wav-journal", "-irtl") == "") { "the journal path is no input" }
}

// #782 gate r2 H1: --iq-replay replaces the input after getopt has read -i (args.c sets the replay as the input once
// the short options are parsed), so a replay start takes no USB receiver, whichever form or order it is given in. The
// long-option pre-scan reads it, which steps over other options' values, the bootstrap's --profile name included, but
// not over the values of the bootstrap's --config and --validate-config.
private fun anIqReplayReplacesTheInput() {
    fun of(vararg args: String) = UsbReceiverKind.sourceOfArgs(arrayOf(*args))
    check(of("-i", "rtl", "--iq-replay", "capture.iq") == "") { "a replay after -i rtl" }
    check(of("--iq-replay", "capture.iq", "-i", "rtl:0:851.0125M") == "") { "a replay before -i rtl" }
    check(of("-i", "rtl", "--iq-replay=capture.iq") == "" && of("--iq-replay=capture.iq", "-iairspy") == "") {
        "a replay attached with ="
    }
    check(of("-i", "rtl", "--iq-replay") == "" && of("-i", "rtl", "--iq-replay=") == "") {
        "a replay without a path is a start the engine's parser refuses"
    }
    check(of("-i", "rtl", "--profile", "--iq-replay", "capture.iq") == "usb") {
        "a profile named --iq-replay is a profile name, as the bootstrap reads it"
    }
    check(of("-i", "rtl", "--profile", "--", "--iq-replay", "capture.iq") == "") { "a profile named -- ends nothing" }
    check(of("-i", "rtl", "--config", "--iq-replay", "capture.iq") == "") {
        "the pre-scan does not step over a --config value that starts with '-'"
    }
    check(of("-i", "rtl", "--iq-replay-rate", "fast") == "usb" && of("-i", "rtl", "--iq-replay-rate=fast") == "usb") {
        "the replay rate alone replays nothing"
    }
    check(of("-i", "rtl", "--api-token", "--iq-replay", "capture.iq") == "usb") {
        "an API token that reads like --iq-replay is a token"
    }
    check(of("-i", "rtl", "--frame-log", "--iq-replay=capture.iq") == "usb") { "another option's value is a value" }
    // An --iq-info inspection prints the file's summary and exits before any input opens.
    check(of("-i", "rtl:0", "--iq-info", "rec.wav") == "") { "an inspection" }
    check(of("-i", "rtl:0", "--iq-info", "rec.wav", "--iq-replay-if") == "") { "an IF recording's inspection" }
    check(of("-i", "rtl", "--iq-info=rec.iq") == "") { "an inspection attached with =" }
    // An option that describes a recording needs a replay or an inspection, or the parser refuses the start.
    check(of("-i", "rtl:0", "--iq-replay-if") == "") { "--iq-replay-if alone" }
    check(of("-i", "rtl", "--if-channel", "right") == "" && of("-i", "rtl", "--if-hz=11000") == "") {
        "an IF setting, separate or attached"
    }
    check(of("-i", "rtl", "--iq-replay-freq", "851.0125") == "") { "a recording's centre" }
    check(of("-i", "rtl", "--frame-log", "--iq-replay-if") == "usb") { "a value that reads like an IF option" }
    check(of("-i", "rtl", "--", "--iq-replay-if") == "usb") { "after -- nothing is an option" }
    // --iq-replay-if takes no value: "--iq-replay-if=x" is no option the parser knows (getopt reads its letters).
    check(of("-i", "rtl", "-J", "--iq-replay-if=events") == "usb") { "--iq-replay-if= is not the flag" }
    check(of("-i", "rtl", "--frame-log", "--iq-info") == "usb") { "a value that reads like --iq-info is a value" }
    check(of("-i", "rtl", "--", "--iq-replay", "capture.iq") == "usb") { "nothing after -- is an option" }
}

// The engine lower-cases a known scheme given in another case at -i (dsd_input_spec_normalize_scheme()), so `RTL:0`
// opens an RTL-SDR; a bare `RTL`, with no colon, is left as written and opens nothing.
private fun aSchemeInAnyCaseIsTheReceiver() {
    fun of(vararg args: String) = UsbReceiverKind.sourceOfArgs(arrayOf(*args))
    check(of("-i", "RTL:0000001") == "usb" && of("-i", "Rtl:0:851M") == "usb" && of("-iRTL:1") == "usb") {
        "an RTL-SDR scheme in any case"
    }
    check(of("-i", "AIRSPY:26a464dc") == "airspy") { "an Airspy scheme in any case" }
    check(of("-i", "RTL") == "" && of("-i", "RTLTCP:h:1234") == "" && of("-i", "AIRSPY") == "") {
        "a bare scheme in another case, and rtl_tcp in any case, are no USB receiver"
    }
}

// The RTL-SDR serial a start's final arguments name, read as the engine's device field grammar reads it: a canonical
// index names none, serial=<sn> always a serial, any other text a serial; one the engine refuses names none.
private fun theArgumentsNameAnRtlSerial() {
    fun of(vararg args: String) = UsbReceiverKind.rtlSerialOfArgs(arrayOf(*args))
    val cases = listOf(
        arrayOf("-i", "rtl:0:851M") to "",
        arrayOf("-i", "rtl:12:851M") to "",
        arrayOf("-i", "rtl") to "",
        arrayOf("-i", "rtl::851M") to "",
        arrayOf("-i", "rtl:2147483647") to "",
        arrayOf("-i", "rtl:2147483648") to "2147483648",
        arrayOf("-i", "rtl:00000001:851M") to "00000001",
        arrayOf("-i", "rtl:01") to "01",
        arrayOf("-i", "rtl:A1B2") to "A1B2",
        arrayOf("-i", "rtl:serial=1090:851M") to "1090",
        arrayOf("-i", "RTL:0000001") to "0000001",
        arrayOf("-i", "rtl:serial=AbC") to "AbC",
        arrayOf("-i", "rtl:serial=") to "",
        arrayOf("-i", "rtl: A") to "",
        arrayOf("-i", "rtl:${"x".repeat(127)}") to "x".repeat(127),
        arrayOf("-i", "rtl:${"x".repeat(128)}") to "",
        arrayOf("-i", "rtltcp:h:1234") to "",
        arrayOf("-i", "airspy:serial=26A464DC") to "",
        arrayOf("-i", "rtl:serial=A:851M", "--iq-replay", "x.iq") to "",
        arrayOf("-i", "rtl:0:851M", "-i", "rtl:serial=B:851M") to "B",
    )
    for ((args, want) in cases) {
        val got = of(*args)
        check(got == want) { "${args.toList()}: expected '$want', got '$got'" }
    }
}

// One comparison for the broker: an RTL-SDR's serial exactly and whole, an Airspy's without case and by its last 16.
private fun serialsCompareAsTheirKind() {
    val long = "RTL-SDR-BLOG-V4-0000000000000001"
    check(UsbReceiverKind.serialOf("usb", long) == long) { "an RTL-SDR keeps its whole serial" }
    check(UsbReceiverKind.serialOf("airspy", "AIRSPY SN:A74068C82F531693") == "A74068C82F531693") {
        "an Airspy keeps its last 16"
    }
    check(UsbReceiverKind.serialOf("usb", null) == "") { "an unreadable serial is empty" }
    check(UsbReceiverKind.sameSerial("usb", "abc", "abc") && !UsbReceiverKind.sameSerial("usb", "abc", "ABC")) {
        "an RTL-SDR's serial compares exactly"
    }
    check(UsbReceiverKind.sameSerial("airspy", "a74068c82f531693", "A74068C82F531693")) { "an Airspy's without case" }
}

fun main() {
    aSchemeInAnyCaseIsTheReceiver()
    theArgumentsNameAnRtlSerial()
    serialsCompareAsTheirKind()
    aStartsReceiverComesFromItsInput()
    anotherOptionsOperandIsNoInput()
    anIqReplayReplacesTheInput()
    airspyBesideUnrelatedDevicesIsAirspy()
    twoRtlDonglesAreUsb()
    rtlAndAirspyAreBoth()
    nothingKnownIsEmpty()
    classificationMatchesTheAccessRequest()
    aLabelBelongsToItsKindOfReceiver()
    println("UsbReceiverKindTest: OK")
}
