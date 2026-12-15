#include "composition.h"
#include "terminal_model.h"
#include "terminal_display.h"
#include "text.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace poppy;
namespace {
void check(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
template<class Terminal> std::string line(const Terminal& terminal, int y) {
    std::string result;
    for (const auto& cell : terminal.row(y)) if (!cell.continuation) appendUtf8(result, cell.ch);
    while (!result.empty() && result.back() == ' ') result.pop_back();
    return result;
}
std::string line(const TerminalModel& terminal, int y, size_t scroll) {
    std::string result;
    for (const auto& cell : terminal.row(y, scroll)) if (!cell.continuation) appendUtf8(result, cell.ch);
    while (!result.empty() && result.back() == ' ') result.pop_back();
    return result;
}
std::string& error_unused() { static std::string error; return error; }
void binaryTests() {
    check(registeredTextExtension(".cpp") && registeredTextExtension(".TXT") && registeredTextExtension(".csv"), "text extensions registered");
    check(!registeredTextExtension("") && !registeredTextExtension(".bin") && !registeredTextExtension(".dat"), "unknown extensions unregistered");
    check(!looksBinary("") && !looksBinary("hello\r\n\tworld\n") && !looksBinary("世界\x1b[31m"), "text is not binary");
    check(looksBinary(std::string("ab\0cd", 5)), "NUL is binary");
    check(looksBinary("\x01\x02\x03" "abcdefg"), "control bytes are binary");
    check(!looksBinary(std::string("\xff\xfe" "a\0", 4)), "UTF-16 BOM left to decodeText");
    check(!looksBinary("caf\xe9 au lait, cr\xe8me br\xfbl\xe9" "e and a long tail of plain words"), "a few invalid bytes are text");
    // A sample cut inside a UTF-8 sequence is not counted as invalid.
    check(!looksBinary(std::string(64 * 1024 - 1, 'a') + "\xe3\x81\x82"), "sample boundary is not binary");
    std::string text;
    check(lossyText(std::string("a\0\xff\xe3\x81\x82", 6), text, error_unused()) && text == "a\xef\xbf\xbd\xef\xbf\xbd\xe3\x81\x82", "lossy text replaces NUL and invalid bytes");
    check(hexDump("", 0, 0).empty(), "empty dump");
    const auto row = hexDump(std::string("Hello, World!\n\0\x01" "AB", 18), 0, 18);
    check(row == "00000000  48 65 6C 6C 6F 2C 20 57  6F 72 6C 64 21 0A 00 01  Hello, World!...\n00000010  41 42                                             AB", "hex rows");
    std::vector<Token> tokens; LexState state = LexState::Normal;
    const auto first = row.substr(0, row.find('\n'));
    lexLine(first, Language::Hex, state, &tokens);
    check(tokens.size() == 2 && tokens[0].begin == 0 && tokens[0].end == 8 && tokens[1].begin == 60 && tokens[1].end == first.size(), "hex row tokens");
    const auto partial = hexDump("xy", 0x100000000ull, 0x200000000ull);
    check(partial.substr(0, 11) == "100000000  " && partial.find("\n... Showing bytes 4294967296-4294967297 of 8589934592.") != std::string::npos, "partial dump offset and note");
    const auto capped = hexDump(std::string(maxHexDumpBytes + 16, 'a'), 0, maxHexDumpBytes + 16);
    check(std::count(capped.begin(), capped.end(), '\n') == static_cast<std::ptrdiff_t>(maxHexDumpBytes / 16), "dump capped");
}
void textTests() {
    binaryTests();
    std::string decoded, encoding, error;
    check(decodeText("\xef\xbb\xbfhello\r\n世界", decoded, encoding, error), "UTF-8 BOM accepted");
    check(decoded == "hello\r\n世界" && encoding == "UTF-8", "UTF-8 BOM removed");
    const std::string utf16{char(0xff), char(0xfe), char(0x42), char(0x30), char(0x3d), char(0xd8), char(0x00), char(0xde)};
    check(decodeText(utf16, decoded, encoding, error) && decoded == "あ😀", "UTF-16 surrogate pair converted");
    const std::string bigEndian{char(0xfe), char(0xff), char(0x30), char(0x42)};
    check(decodeText(bigEndian, decoded, encoding, error) && decoded == "あ", "UTF-16 big endian converted");
    check(!decodeText(std::string("a\0b", 3), decoded, encoding, error), "binary rejected");
    const std::string replacement = u8"\ufffd";
    struct InvalidText { std::string bytes, expected; };
    for (const auto& test : {
        InvalidText{"\x80", replacement},
        InvalidText{"\xff", replacement},
        InvalidText{"\xc0\xaf", replacement + replacement},
        InvalidText{"\xed\xa0\x80", replacement + replacement + replacement},
        InvalidText{"\xf4\x90\x80\x80", replacement + replacement + replacement + replacement},
        InvalidText{"\xe3\x81", replacement + replacement},
        InvalidText{"before\xe3\r\nafter", "before" + replacement + "\r\nafter"},
        InvalidText{u8"前😀" "\x80" u8"後", u8"前😀" + replacement + u8"後"},
        InvalidText{"\xff" u8"\ufffd" "\xff", replacement + replacement + replacement}
    }) {
        check(decodeText(test.bytes, decoded, encoding, error) && decoded == test.expected && encoding == "UTF-8", "invalid UTF-8 bytes replaced without swallowing valid text");
        check(decodeText("\xef\xbb\xbf" + test.bytes, decoded, encoding, error) && decoded == test.expected, "mixed UTF-8 with BOM replaced");
    }
    check(!decodeText(std::string("a\xff\0b", 4), decoded, encoding, error), "NUL still rejected after replacement");
    std::string limit(maxFileBytes - 3, 'a'); limit += '\xff';
    check(decodeText(limit, decoded, encoding, error) && decoded.size() == maxFileBytes && decoded.substr(decoded.size() - 3) == replacement, "replacement at decoded size limit accepted");
    limit += 'a';
    check(!decodeText(limit, decoded, encoding, error) && error == "Decoded text exceeds the 16 MiB preview limit.", "replacement expansion beyond decoded size limit rejected");
    check(!decodeText(std::string(maxFileBytes / 3 + 1, '\x80'), decoded, encoding, error), "repeated replacement expansion bounded");
    const std::string brokenSurrogate{char(0xff), char(0xfe), char(0x00), char(0xdc)};
    check(!decodeText(brokenSurrogate, decoded, encoding, error), "unpaired UTF-16 surrogate rejected");
    check(decodeText(replacement, decoded, encoding, error) && decoded == replacement, "literal replacement character is valid UTF-8");
    size_t p = 0; decodeUtf8("\xe3\x81", p, false); check(p == 0, "incomplete streaming scalar retained");
    p = 0; decodeUtf8("\xe3\x1b", p, false); check(p == 1, "invalid streaming scalar does not swallow ESC");

    Document document; document.text = "/* comment\r\nstill comment */ int value = 42;\n"; document.language = Language::CLike;
    indexDocument(document);
    check(document.lines.size() == 3 && document.line(0) == "/* comment" && document.line(2).empty(), "CRLF and trailing empty line indexed");
    check(document.states[1] == LexState::BlockComment && document.states[2] == LexState::Normal, "multiline lexer state indexed");
    LexState state = document.states[1]; std::vector<Token> tokens;
    lexLine(document.line(1), document.language, state, &tokens);
    check(!tokens.empty() && tokens[0].style == Style::Comment && state == LexState::Normal, "visible line starts in its stored lexical state");
    bool keyword = false, number = false;
    for (const auto& token : tokens) { keyword |= token.style == Style::Keyword; number |= token.style == Style::Number; }
    check(keyword && number, "tokens after closing comment recognized");
    state = LexState::Normal; lexLine("x = '''hello", Language::Python, state); check(state == LexState::TripleSingle, "Python triple string opens");
    lexLine("world''' # end", Language::Python, state, &tokens); check(state == LexState::Normal && tokens.back().style == Style::Comment, "Python triple string closes");
    state = LexState::Normal; lexLine("`hello", Language::CLike, state, &tokens); check(state == LexState::Backtick && tokens.front().begin == 0, "template literal delimiter highlighted");
    {
        auto styleAt = [&](size_t at) { for (const auto& token : tokens) if (token.begin <= at && at < token.end) return token.style; return Style::Text; };
        const std::string_view nested = "const a = `x ${b ? `y` : c} z`; return a;";
        state = LexState::Normal; lexLine(nested, Language::CLike, state, &tokens);
        check(state == LexState::Normal, "nested template literal closes on the same line");
        check(styleAt(nested.find("b ?")) == Style::Text && styleAt(nested.find("y`")) == Style::String && styleAt(nested.find(" z")) == Style::String,
            "template interpolation is code and nested template is string");
        check(styleAt(nested.find("return")) == Style::Keyword, "code after nested template literal is not a string");
        state = LexState::Normal; lexLine("`a ${f({", Language::CLike, state, &tokens);
        check(state != LexState::Normal && state != LexState::Backtick, "open interpolation carries to the next line");
        const std::string_view rest = "}).x} b` + if";
        lexLine(rest, Language::CLike, state, &tokens);
        check(state == LexState::Normal && styleAt(rest.find(" b")) == Style::String && styleAt(rest.find("if")) == Style::Keyword, "multiline interpolation returns to template text");
        state = LexState::Normal; lexLine("`a \\` ${'}'} b", Language::CLike, state, &tokens);
        check(state == LexState::Backtick, "escaped backtick and quoted brace keep the template open");
    }
    check(cellWidth(U'あ') == 2 && cellWidth(U'A') == 1 && cellWidth(U'\u0301') == 0, "CJK and combining widths");
    {
        auto styleAt = [&](size_t at) { for (const auto& token : tokens) if (token.begin <= at && at < token.end) return token.style; return Style::Text; };
        check(languageFor(".PHP") == Language::Php, "PHP language detection");
        const std::string_view code = "<?php FOREACH ($items as $item) { echo \"x\"; } # done";
        state = LexState::Normal; lexLine(code, Language::Php, state, &tokens);
        check(styleAt(code.find("php")) == Style::Keyword && styleAt(code.find("FOREACH")) == Style::Keyword && styleAt(code.find("echo")) == Style::Keyword,
            "PHP keywords are highlighted case-insensitively");
        check(styleAt(code.find("\"x")) == Style::String && styleAt(code.find("# done")) == Style::Comment, "PHP strings and hash comments highlighted");
        check(styleAt(code.find("items")) == Style::Text, "PHP variables are not keywords");
        const std::string_view attr = "#[Route] function f() { /* c */ } // end";
        state = LexState::Normal; lexLine(attr, Language::Php, state, &tokens);
        check(styleAt(attr.find("Route")) == Style::Text && styleAt(attr.find("function")) == Style::Keyword && styleAt(attr.find("c */")) == Style::Comment
            && styleAt(attr.find("// end")) == Style::Comment, "PHP attributes are code and C-style comments work");
    }
    check(languageFor(".TSX") == Language::CLike && languageFor(".unknown") == Language::Plain, "language detection");
    state = LexState::Normal; lexLine("-old", Language::Diff, state, &tokens); check(tokens[0].style == Style::Removed, "diff removal highlighted");
}
void terminalTests() {
    TerminalModel terminal(8, 3);
    terminal.feed("hello\rX"); check(line(terminal, 0) == "Xello", "CR overwrites without erasing the row");
    terminal.feed("\x1b[2J\x1b[H"); check(line(terminal, 0).empty(), "erase screen and home");
    terminal.feed("\xe3\x81"); check(terminal.cursorX() == 0, "split UTF-8 waits for final byte");
    terminal.feed("\x82!"); check(line(terminal, 0) == "あ!" && terminal.cursorX() == 3, "split CJK occupies two cells");
    check(terminal.row(0)[1].continuation, "wide continuation recorded");
    terminal.feed("\r\x1b[2GX"); check(terminal.row(0)[0].ch == U' ' && !terminal.row(0)[1].continuation, "overwriting wide continuation clears its lead");

    TerminalModel colors(8, 2);
    colors.feed("\x1b[38;2;1;2"); colors.feed(";3mX\x1b[0mY");
    check(colors.row(0)[0].fg == rgb(1,2,3) && colors.row(0)[1].fg == foreground, "split CSI truecolor and reset");
    colors.feed("\x1b[48;5;196mZ"); check(colors.row(0)[2].bg == rgb(255,0,0), "256 color background");

    TerminalModel wrap(4, 2); wrap.feed("abcd"); check(wrap.cursorY() == 0, "wrap is delayed until next printable character");
    wrap.feed("e"); check(line(wrap, 0) == "abcd" && line(wrap, 1) == "e", "delayed wrapping advances a row");
    wrap.feed("\x1b[?7l\x1b[2;4HXY"); check(line(wrap, 1) == "e  Y", "disabled wrapping overwrites last column");

    TerminalModel scroll(8, 2); scroll.feed("one\r\ntwo\r\nthree");
    check(scroll.historySize() == 1 && line(scroll, 0) == "two" && line(scroll, 0, 1) == "one", "scrollback retains previous row");
    scroll.feed("\x1b[?1049hALT\x1b[?2004h");
    check(scroll.alternate() && line(scroll, 0) == "ALT" && scroll.historySize() == 0 && scroll.bracketedPaste(), "alternate buffer and bracketed paste");
    scroll.feed("\x1b[?1049l"); check(!scroll.alternate() && line(scroll, 1) == "three" && scroll.cursorX() == 5, "normal screen and cursor restored");
    scroll.feed("\x1b[3J"); check(scroll.historySize() == 0, "explicit history erase");

    TerminalModel region(6, 4); region.feed("A\r\nB\r\nC\r\nD\x1b[2;3r\x1b[3;1H\n");
    check(line(region, 0) == "A" && line(region, 1) == "C" && line(region, 2).empty() && line(region, 3) == "D" && region.historySize() == 0, "scroll region preserves surrounding rows");
    region.feed("\x1b[?6h\x1b[1;1HX"); check(line(region, 1) == "X", "origin mode addresses relative to scroll region");

    TerminalModel query(12, 3); std::string response;
    query.reply = [&](std::string bytes) { response += bytes; };
    query.feed("\x1b[2;3HX\x1b[6n"); check(response == "\x1b[2;4R", "cursor position query");
    response.clear(); query.feed("\x1b]11;?\x1b"); query.feed("\\"); check(response == "\x1b]11;rgb:1616/1919/1f1f\x1b\\", "split OSC theme query");
    response.clear(); query.feed("\x1b]52;c;aGVsbG8=\a"); check(response.empty(), "OSC clipboard request has no side effects");
    query.feed("\x1bPignored\x1b\\Z"); check(line(query, 1) == "  XZ", "DCS ignored until string terminator");
    query.feed("\x1b[" + std::string(1024, '1') + "mQ"); check(line(query, 1) == "  XZQ", "oversized CSI discarded and parser recovers");

    TerminalModel shell(12, 3);
    shell.feed("\x1b]133;A\x07$ \x1b]133;D;0\x07"); check(shell.commandState() == poppy::ShellCommandState::None && shell.commandSequence() == 0, "a finish without a started command changed the state");
    shell.feed("\x1b]133;C\x07"); check(shell.commandState() == poppy::ShellCommandState::Running && shell.commandSequence() == 1, "OSC 133;C starts a command");
    shell.feed("\x1b]133;D;0\x1b"); shell.feed("\\"); check(shell.commandState() == poppy::ShellCommandState::Succeeded && shell.commandSequence() == 2, "split OSC 133;D;0 succeeds");
    shell.feed("\x1b]133;D;1\x07"); check(shell.commandState() == poppy::ShellCommandState::Succeeded && shell.commandSequence() == 2, "a prompt redraw replaced the last result");
    shell.feed("\x1b]133;C;cmdline=x\x07\x1b]133;D;130;aid=1\x07"); check(shell.commandState() == poppy::ShellCommandState::Failed && shell.commandSequence() == 4, "a nonzero status with options fails");
    shell.feed("\x1b]133;C\x07\x1b]133;D\x07"); check(shell.commandState() == poppy::ShellCommandState::Succeeded, "a finish without a status succeeds");
    check(line(shell, 0) == "$", "shell integration marks are not printed");

    TerminalModel edits(8, 2); edits.feed("abcdef\r\x1b[3G\x1b[2P"); check(line(edits, 0) == "abef", "delete characters shifts row");
    edits.feed("\x1b[2@XY"); check(line(edits, 0) == "abXYef", "insert characters shifts row");
    edits.feed("\x1b" "7\x1b[2;1HZ\x1b" "8"); check(edits.cursorY() == 0 && edits.cursorX() == 4, "save and restore cursor");

    TerminalModel resized(8, 4); resized.feed("A\r\nB\r\nC\r\nD"); resized.resize(4, 2);
    check(resized.cursorY() == 1 && line(resized, 0) == "C" && line(resized, 1) == "D", "shrinking pane keeps cursor visible");
    TerminalModel wideEnd(4, 2); wideEnd.feed("abあ"); wideEnd.resize(4, 3);
    check(wideEnd.row(0)[2].ch == U'あ' && wideEnd.row(0)[3].continuation, "resize keeps a complete wide glyph at right edge");
    wideEnd.resize(3, 3); check(wideEnd.row(0)[2].ch == U' ', "resize removes clipped wide glyph");

    TerminalModel bounded(500, 2); const std::string full(500, 'x');
    for (size_t i = 0; i < historyCellLimit / 500 + 100; ++i) bounded.feed(full + "\r\n");
    check(bounded.historySize() == historyCellLimit / 500, "history cell budget enforced");
    bounded.resize(8, 2); for (size_t i = 0; i < historyLineLimit + 100; ++i) bounded.feed("x\r\n");
    check(bounded.historySize() == historyLineLimit, "history line budget enforced across resizes");
    check(line(bounded, 0, 1) == "x" && bounded.row(0, 1).size() == 1, "history omits trailing default blanks");
    TerminalModel colored(8, 2); colored.feed("\x1b[44m\x1b[2Ka\r\n\x1b[0m\r\n");
    check(colored.row(0, 1).size() == 8, "history keeps colored trailing blanks");
    check(sizeof(Cell) <= 16, "cell memory budget");
}
void terminalTitleTests() {
    TerminalModel terminal(12, 3), other;
    check(terminal.title().empty(), "terminal starts without a process title");
    terminal.feed("abc\x1b]0;PowerShell\a");
    check(terminal.title() == "PowerShell", "OSC 0 sets the title without a reply handler");
    terminal.feed("\x1b]2;Codex; project\x1b\\");
    check(terminal.title() == "Codex; project", "OSC 2 accepts ST and semicolons in titles");
    check(line(terminal, 0) == "abc" && terminal.cursorX() == 3 && terminal.cursorY() == 0,
          "title changes do not print text or move the cursor");
    check(other.title().empty(), "terminal titles are isolated between sessions");

    terminal.feed("\x1b]2;日本");
    check(terminal.title() == "Codex; project", "unfinished OSC does not change the title");
    terminal.feed("語 😀\x1b");
    check(terminal.title() == "Codex; project", "split ST waits for its final byte");
    terminal.feed("\\");
    check(terminal.title() == "日本語 😀", "split OSC preserves Unicode titles");
    const std::string bytewise = "\x1b]0;分割 😀\x1b\\";
    for (const char c : bytewise) terminal.feed(std::string_view(&c, 1));
    check(terminal.title() == "分割 😀", "OSC and UTF-8 can be split at every byte");

    std::string response;
    terminal.reply = [&](std::string bytes) { response += bytes; };
    terminal.feed("\x1b]1;icon only\a\x1b]8;;https://example.test\x1b\\\x1b]52;c;aGVsbG8=\a");
    check(terminal.title() == "分割 😀" && response.empty(), "unrelated OSC commands do not change the title or reply");
    terminal.feed("\x1b]11;?\a");
    check(response == "\x1b]11;rgb:1616/1919/1f1f\x1b\\" && terminal.title() == "分割 😀",
          "theme queries still work after title updates");

    terminal.feed("\x1b]2;\a");
    check(terminal.title().empty(), "an empty title clears the process title");
    terminal.feed("\x1b]0;\x1b\\");
    check(terminal.title().empty(), "OSC 0 can also clear the title");
    terminal.feed("\x1b]2;line\n\t\r\x7f\xc2\x85title\a");
    check(terminal.title() == "linetitle", "control characters are removed from titles");
    terminal.feed("\x1b]2;bad\xe3\x81\a");
    check(terminal.title() == "bad\xef\xbf\xbd\xef\xbf\xbd", "incomplete UTF-8 is replaced when OSC terminates");

    const std::string longest(254, 'x');
    terminal.feed("\x1b]2;" + longest + "\a");
    check(terminal.title() == longest, "OSC title at the sequence size limit is accepted");
    terminal.feed("\x1b]2;" + std::string(255, 'y') + "\aZ");
    check(terminal.title() == longest && line(terminal, 0) == "abcZ", "oversized OSC is discarded through BEL");
    terminal.feed("\x1b]0;" + std::string(4096, 'z') + "0;forged\x1b");
    terminal.feed("\\Q");
    check(terminal.title() == longest && line(terminal, 0) == "abcZQ", "oversized split OSC is discarded through ST");
    terminal.feed("\x1b]2;recovered\a");
    check(terminal.title() == "recovered", "title parser recovers after oversized OSC");
    terminal.feed("\x1b" "c");
    check(terminal.title().empty(), "terminal reset clears the previous process title");
}
void terminalNotificationErrorTests() {
    TerminalModel terminal(12, 3);
    std::vector<std::string> errors;
    terminal.notificationError = [&](std::string code) { errors.push_back(std::move(code)); };
    terminal.feed("abc\x1b]777;poppy;error;missing-event-");
    check(errors.empty(), "An incomplete diagnostic opened an error popup");
    terminal.feed("socket\a");
    const std::string split = "\x1b]777;poppy;error;relay-send-failed\x1b\\";
    for (const char ch : split) terminal.feed(std::string_view(&ch, 1));
    terminal.feed("\x1b]777;poppy;error;event-socket-recovered\a");
    check(errors == std::vector<std::string>{"missing-event-socket", "relay-send-failed", "event-socket-recovered"},
        "Notification errors were lost or mixed across split terminal output");
    terminal.feed("\x1b]777;poppy;error;unknown\a\x1b]777;poppy;error;relay-send-failed;extra\a");
    terminal.feed("\x1b]777;poppy;error;" + std::string(300, 'x') + "\a");
    check(errors.size() == 3 && line(terminal, 0) == "abc" && terminal.title().empty(),
        "Invalid diagnostics changed the UI or diagnostic codes leaked into terminal text");
}
void terminalDisplayTests() {
    TerminalModel query(4, 2); std::string response;
    query.reply = [&](std::string bytes) { response += bytes; };
    query.feed("abcd\x1b[?2026$"); query.feed("p");
    check(response == "\x1b[?2026;2$y", "synchronized output query reports supported and reset");
    response.clear(); query.feed("\x1b[?2026"); query.feed("h\x1b[?2026$p");
    check(query.synchronizedOutput() && response == "\x1b[?2026;1$y", "split begin marker and active mode query");
    query.feed("\x1b[?2026lE");
    check(!query.synchronizedOutput() && line(query, 0) == "abcd" && line(query, 1) == "E", "sync controls and queries preserve delayed wrapping");
    query.feed("\x1b[?2026h\x1b" "c"); check(!query.synchronizedOutput(), "terminal reset releases synchronized output");

    TerminalModel model(12, 3); TerminalDisplay display;
    model.feed("old"); display.update(model, 0, 0, true);
    model.feed("\x1b[?2026h\x1b[H\x1b[2J\x1b[31m途中\x1b[?25l"); display.changed();
    check(!display.update(model, 0, 10) && display.pending(), "begin marker defers presentation");
    check(!display.update(model, 0, 500) && line(display, 0) == "old" && display.cursorX() == 3 && display.cursorVisible(), "incidental paints retain committed text and cursor");
    model.feed("\x1b[H\x1b[2J完成\x1b[?25h\x1b[?2026"); display.changed();
    check(!display.update(model, 0, 501) && line(display, 0) == "old", "split end marker does not expose intermediate text");
    model.feed("l"); display.changed();
    check(display.update(model, 0, 502) && line(display, 0) == "完成" && display.cursorX() == 4 && !display.pending(), "completed frame is presented with its cursor");
    check(display.row(0)[0].fg == model.row(0)[0].fg && display.row(0)[1].continuation, "committed frame retains colors and wide cells");

    // Simulate resume output split into the same 8 KiB chunks used by the UI.
    std::string replay = "\x1b[?2026h";
    for (int i = 0; i < 4000; ++i) replay += "history entry\r\n";
    replay += "\x1b[H\x1b[2Jready\x1b[?2026l";
    uint64_t tick = 600;
    for (size_t offset = 0; offset < replay.size(); offset += 8192) {
        model.feed(std::string_view(replay).substr(offset, 8192)); display.changed();
        const bool last = offset + 8192 >= replay.size();
        check(display.update(model, 0, tick) == last, "replayed history is only presented after its end marker");
        check(line(display, 0) == (last ? "ready" : "完成"), "resume does not flash replayed history");
        ++tick;
    }

    model.feed("\x1b[?2026h\rtimeout"); display.changed();
    check(!display.update(model, 0, 1000), "incomplete synchronized output waits");
    model.feed("\x1b[?2026h"); display.changed();
    check(!display.update(model, 0, 1999), "repeated begin marker does not restart the timeout");
    check(display.update(model, 0, 2000) && !model.synchronizedOutput() && !display.pending(), "missing end marker is released after one second without more output");
    model.feed("\x1b[?2026h\rended"); display.changed(); display.update(model, 0, 2010);
    check(display.update(model, 0, 2011, true) && !model.synchronizedOutput() && line(display, 0).substr(0, 5) == "ended", "process exit forces the final frame without waiting for a marker");
}
void terminalInputTests() {
    TerminalModel model(80, 3); TerminalDisplay display;
    model.feed(std::string(60, 'x'));
    display.update(model, 0, 0, true);
    for (uint64_t now = 1; now <= 10; ++now) {
        check(!display.pending() && !display.update(model, 0, now), "typing alone does not redraw an unchanged frame");
        model.feed("\b"); display.changed();
        check(display.update(model, 0, now) && display.cursorX() == model.cursorX(), "backspace moves the displayed cursor immediately");
        model.feed("\x1b[K"); display.changed();
        check(display.update(model, 0, now), "a split erase is presented in the same clock tick without a frame delay");
        check(line(display, 0) == std::string(static_cast<size_t>(model.cursorX()), 'x'), "backspace immediately presents the erased text");
    }

    model.feed("!"); display.changed();
    check(display.update(model, 0, 500), "delayed echo is presented as soon as it arrives");
    model.feed("?"); display.changed();
    check(display.update(model, 0, 500), "ordinary output is also immediate in the same clock tick");
    for (uint64_t now = 501; now <= 550; ++now) {
        model.feed("\r\x1b[Kprogress " + std::to_string(now)); display.changed();
        check(display.update(model, 0, now) && line(display, 0) == "progress " + std::to_string(now), "continuous output never waits for quiet or a frame deadline");
    }
    for (uint64_t now = 551; now <= 570; ++now) {
        const int columns = now % 2 ? 40 : 80;
        model.resize(columns, 3); display.changed();
        check(display.update(model, 0, now) && display.columns() == columns && display.rows() == 3, "each resize is presented immediately without a settling timer");
    }
    check(!display.pending() && !display.update(model, 0, 600), "an idle terminal does not keep repainting");

    const std::string beforeSync = line(display, 0);
    model.feed("\x1b[?2026h\r\x1b[Kincomplete"); display.changed();
    check(!display.update(model, 0, 1000) && line(display, 0) == beforeSync && model.synchronizedOutput(), "immediate output still honors an application's synchronized frame");
    check(display.synchronizationDeadline() == 2000, "only explicit synchronized output schedules a timeout");
    model.feed("\r\x1b[Kcomplete\x1b[?2026l"); display.changed();
    check(display.update(model, 0, 1000) && line(display, 0) == "complete" && !display.synchronizationDeadline(), "a synchronized frame commits in the same clock tick as its end marker");

    for (const auto* prefix : {"$ ", "PS C:> ", "user@host:~$ "}) {
        TerminalModel shell(40, 3); TerminalDisplay prompt;
        shell.feed(prefix); prompt.update(shell, 0, 0, true);
        for (uint64_t now = 1; now <= 10; ++now) {
            shell.feed("\r\n"); prompt.changed();
            check(prompt.update(shell, 0, now) && prompt.cursorY() == shell.cursorY(), "each Enter immediately advances the displayed shell cursor");
            // Shells can send the prompt separately after evaluating its contents.
            shell.feed("\x1b[32m" + std::string(prefix) + "\x1b[0m"); prompt.changed();
            check(prompt.update(shell, 0, now) && line(prompt, prompt.cursorY()) == line(shell, shell.cursorY()) && prompt.cursorX() == shell.cursorX(),
                "every shell prompt is presented in the same clock tick as Enter without another debounce");
        }
    }
}
void terminalScrollTests() {
    TerminalModel model(16, 3); TerminalDisplay display;
    for (int i = 0; i < 12; ++i) model.feed("line " + std::to_string(i) + "\r\n");
    display.update(model, 0, 0, true);
    uint64_t now = 1;
    for (size_t scroll : {1u, 2u, 3u, 4u, 3u, 2u, 1u, 0u}) {
        check(display.update(model, scroll, now++), "each scroll position is presented immediately during continuous wheel input");
        check(line(display, 0) == line(model, 0, scroll) && display.cursorVisible() == (scroll == 0), "scroll presents the requested history and cursor state");
        check(!display.pending(), "scrolling alone does not start an output batching timer");
    }

    model.feed("new"); display.changed();
    check(display.update(model, 0, 20), "new output is immediate before scrolling");
    check(display.update(model, 1, 21) && line(display, 0) == line(model, 0, 1), "scrolling immediately presents the requested history");
    model.feed("!"); display.changed();
    check(display.update(model, 1, 22), "new output is immediate at the same scroll position");
    check(display.update(model, 0, 23) && line(display, 2) == line(model, 2), "returning to the live screen is immediate");

    const std::string beforeSync = line(display, 0);
    model.feed("\x1b[?2026h\x1b[H\x1b[2Jincomplete"); display.changed();
    check(!display.update(model, 2, 31) && model.synchronizedOutput() && line(display, 0) == beforeSync, "scrolling cannot release synchronized output or expose a partial frame");
    model.feed("\x1b[?2026l"); display.changed();
    check(display.update(model, 2, 32) && line(display, 0) == line(model, 0, 2), "a scroll requested during synchronized output appears when the frame completes");
}
void terminalCopyTests() {
    TerminalModel model(12, 3); TerminalDisplay display;
    model.feed("A日本😀Z\r\n  two  \r\nlast");
    display.update(model, 0, 0, true);
    check(display.selectedText(0, 1) == "A", "copy can select exactly one character");
    check(display.selectedText(8, 0) == "A日本😀Z", "backward selection copies in reading order");
    check(display.selectedText(2, 3) == "日" && display.selectedText(1, 2) == "日", "copy includes a whole CJK character from either half");
    check(display.selectedText(5, 6) == "😀" && display.selectedText(6, 7) == "😀", "copy retains a whole supplementary Unicode character");
    check(display.selectionRange(6, 7) == std::make_pair(5, 7), "copy and highlighting use the same wide-character range");
    check(display.selectedText(2, 2).empty() && display.selectionRange(2, 2) == std::make_pair(2, 2), "a single click does not select even half of a wide character");
    check(display.selectedText(-1, 3).empty() && display.selectedText(1000, 1001).empty(), "absent and out-of-view selections are empty");
    check(display.selectedText(0, 19) == "A日本😀Z\r\n  two", "multiline copy uses CRLF, keeps indentation and drops row padding");
    check(display.selectedText(0, 1000) == "A日本😀Z\r\n  two\r\nlast", "selection extending past the screen is bounded");
    model.feed("\x1b[?2026h\x1b[H\x1b[2Jincomplete"); display.changed(); display.update(model, 0, 10);
    check(display.selectedText(0, 8) == "A日本😀Z", "copy uses the displayed frame during synchronized output");

    TerminalModel history(8, 2); TerminalDisplay scrolled;
    history.feed("first\r\nsecond\r\nthird"); scrolled.update(history, 1, 0, true);
    check(scrolled.selectedText(0, 16) == "first\r\nsecond", "copy uses the visible scrollback rather than the live screen");
}
void terminalSelectionScrollTests() {
    TerminalModel model(8, 2); TerminalDisplay display;
    model.feed("first\r\nsecond\r\nthird\r\nfourth\r\nfifth");
    display.update(model, 0, 0, true);
    display.beginSelection(0); display.extendSelection(model, 6);
    check(display.hasSelection() && display.selectedText() == "fourth", "drag selects the committed terminal text");
    display.update(model, 1, 1);
    check(display.selectionRange() == std::make_pair(8, 14) && display.selectedText() == "fourth", "scrolling moves highlighting with the selected row");
    display.update(model, 3, 2);
    check(display.hasSelection() && display.selectionRange() == std::make_pair(16, 16) && display.selectedText() == "fourth", "selection and copy survive scrolling completely off screen");
    display.update(model, 0, 3);
    check(display.selectionRange() == std::make_pair(0, 6), "scrolling back restores the original highlight");
    display.beginSelection(6); display.extendSelection(model, 0);
    display.update(model, 3, 4);
    display.extendSelection(model, 0);
    check(display.selectedText() == "first\r\nsecond\r\nthird\r\nfourth", "backward drag across scroll positions includes hidden intervening rows");
    check(display.selectionRange() == std::make_pair(0, 16), "a selection spanning the viewport highlights all visible cells");
    display.beginSelection(2); display.update(model, 0, 5); display.extendSelection(model, 13);
    check(display.selectedText() == "rst\r\nsecond\r\nthird\r\nfourth\r\nfifth", "forward drag across scroll positions keeps both endpoints and row boundaries");
    display.clearSelection();
    check(!display.hasSelection() && display.selectedText().empty() && display.selectionRange() == std::make_pair(0, 0), "clearing also discards an off-screen selection");
    display.beginSelection(0); display.extendSelection(model, 0);
    check(!display.hasSelection() && display.selectedText().empty(), "a click still does not select text");

    TerminalModel unicode(12, 2); TerminalDisplay wide;
    unicode.feed("A日本😀Z\r\nnext"); wide.update(unicode, 0, 0, true);
    wide.beginSelection(2); wide.extendSelection(unicode, 6);
    unicode.feed("\r\nlast"); wide.changed(); wide.update(unicode, 0, 40);
    check(wide.hasSelection() && wide.selectionRange() == std::make_pair(0, 0) && wide.selectedText() == "日本😀", "output scroll keeps the selected Unicode text off screen");
    wide.update(unicode, 1, 41);
    check(wide.selectionRange() == std::make_pair(1, 7) && wide.selectedText() == "日本😀", "wide-character highlight is restored on returning to history");
    unicode.feed("\x1b[?2026h\x1b[H\x1b[2Jpartial"); wide.changed();
    check(!wide.update(unicode, 0, 42), "selection scrolling respects a synchronized frame");
    wide.beginSelection(2); wide.extendSelection(unicode, 6);
    check(wide.selectedText() == "日本😀", "selecting during synchronized output reads the displayed cells");
    unicode.feed("\x1b[?2026l"); wide.changed(); wide.update(unicode, 0, 43);
    check(wide.hasSelection() && wide.selectedText() == "日本😀", "a delayed scroll commit preserves selected text");

    TerminalModel bounded(8, 2); TerminalDisplay history;
    for (size_t i = 0; i < historyLineLimit + 2; ++i) bounded.feed("row\r\n");
    history.update(bounded, 0, 0, true);
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.feed("next\r\n"); history.changed(); history.update(bounded, 1, 40);
    check(history.selectionRange() == std::make_pair(0, 3) && history.selectedText() == "row", "history eviction does not shift the selection onto a different row");
    history.update(bounded, bounded.historySize(), 41);
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.feed("drop\r\n"); history.changed(); history.update(bounded, bounded.historySize(), 80);
    check(!history.hasSelection(), "selection is cleared when its text leaves the history budget");
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.feed("\x1b[3J"); history.changed(); history.update(bounded, 0, 120);
    check(!history.hasSelection(), "erasing selected history clears its selection");
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.feed("\x1b[?1049hALT\x1b[?1049l"); history.changed(); history.update(bounded, 0, 160);
    check(!history.hasSelection(), "switching terminal buffers invalidates old selection coordinates");
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.resize(10, 3); history.changed(); history.update(bounded, 0, 300);
    check(!history.hasSelection(), "resizing invalidates the selected cell coordinates");
    history.beginSelection(0); history.extendSelection(bounded, 3);
    bounded.feed("\x1b" "c"); history.changed(); history.update(bounded, 0, 340);
    check(!history.hasSelection(), "terminal reset clears selection without reusing old row coordinates");
}
void terminalWrapMetadataTests() {
    TerminalModel model(5, 3);
    model.feed("abcd日Z");
    check(model.wrappedLength(0) == 4 && model.wrappedLength(1) == 0, "wide autowrap records the content length without padding");
    model.feed("\x1b[1;5H\n");
    check(!model.wrappedLength(0), "explicit line feed breaks a previous automatic continuation");
    model.feed("\x1b[HabcdefghijklmnoP");
    check(model.wrappedLength(0) == 5 && model.wrappedLength(1) == 5 && !model.wrappedLength(2), "scrolling preserves live automatic continuations");
    model.feed("\x1b[?1049h");
    check(!model.wrappedLength(0), "alternate screens start without old wrap metadata");
    model.feed("\x1b[?1049l");
    check(model.wrappedLength(0) == 5, "returning to the normal screen restores its wrap metadata");
    model.feed("\x1b[1;1H\x1b[K");
    check(!model.wrappedLength(0), "erasing to the right edge clears a continuation");
    model.resize(6, 2);
    check(!model.wrappedLength(0) && !model.wrappedLength(1), "resize discards stale wrap links");
    model.feed("\x1b" "c");
    check(!model.wrappedLength(0) && !model.wrapPending(), "reset clears wrap metadata");
}
}
void compositionEditTests() {
    auto edit = compositionEdit(u"", u"k");
    check(edit.erase == 0 && edit.insert == u"k", "the first preedit is sent as input");
    edit = compositionEdit(u"k", u"か");
    check(edit.erase == 1 && edit.insert == u"か", "a romaji intermediate is replaced by its kana");
    edit = compositionEdit(u"か", u"かん");
    check(edit.erase == 0 && edit.insert == u"ん", "typing ahead keeps the shared prefix");
    edit = compositionEdit(u"かんじ", u"漢字");
    check(edit.erase == 3 && edit.insert == u"漢字", "conversion rewrites only the changed text");
    edit = compositionEdit(u"漢字", u"");
    check(edit.erase == 2 && edit.insert.empty(), "cancel erases the sent preedit");
    edit = compositionEdit(u"a😀b", u"a");
    check(edit.erase == 2, "a surrogate pair is erased with one Backspace");
    edit = compositionEdit(u"\xd83d\xde00", u"\xd83d\xde01");
    check(edit.erase == 1 && edit.insert == u"\xd83d\xde01", "a shared high surrogate does not split a code point");
}
void echoedCompositionTests() {
    const auto columns = [](const CompositionLayout& layout) {
        std::string result;
        for (const auto& glyph : layout.glyphs) result += std::to_string(glyph.row) + ":" + std::to_string(glyph.column) + " ";
        return result;
    };
    TerminalModel model(10, 3); TerminalDisplay display;
    model.feed("$ かんじdef\x1b[1;9H"); display.update(model, 0, 0, true);
    auto layout = display.echoedComposition({u"かんじ", {}, 3});
    check(columns(layout) == "0:2 0:4 0:6 " && layout.caretRow == 0 && layout.caretColumn == 8,
        "echoed composition ends at the cursor");
    layout = display.echoedComposition({u"かんじ", {}, 1});
    check(layout.caretColumn == 4, "the IME caret maps to its glyph cell");
    check(display.echoedComposition({u"漢字", {}, 2}).glyphs.empty(), "a pending echo is not decorated");
    check(display.echoedComposition({u"じ", {}, 1}).glyphs.size() == 1, "only the cells before the cursor are matched");

    TerminalModel wrapped(5, 3); TerminalDisplay multiline;
    wrapped.feed("abcd日本"); multiline.update(wrapped, 0, 0, true);
    layout = multiline.echoedComposition({u"d日本", {}, 3});
    check(columns(layout) == "0:3 1:0 1:2 ", "composition spans an automatic wrap without its padding cell");
    check(multiline.echoedComposition({u"Zd日本", {}, 4}).glyphs.empty(), "a mismatch before a wrap rejects the echo");

    TerminalModel edge(4, 2); TerminalDisplay pending;
    edge.feed("ab日"); pending.update(edge, 0, 0, true);
    layout = pending.echoedComposition({u"日", {}, 1});
    check(columns(layout) == "0:2 " && layout.endColumn == 4, "a pending autowrap ends the composition at the right edge");

    TerminalModel hard(6, 3); TerminalDisplay lines;
    hard.feed("abc\r\nde"); lines.update(hard, 0, 0, true);
    check(lines.echoedComposition({u"cde", {}, 3}).glyphs.empty(), "a hard line break ends the echoed composition");
}
void predictedCompositionTests() {
    const auto text = [](const TerminalPrediction& prediction, int y) {
        std::string result;
        for (const auto& cell : prediction.cells[y]) if (!cell.continuation) appendUtf8(result, cell.ch);
        while (!result.empty() && result.back() == ' ') result.pop_back();
        return result;
    };
    TerminalModel model(10, 3); TerminalDisplay display;
    model.feed("$ "); display.update(model, 0, 0, true);
    auto prediction = display.predictComposition({u"かん", {}, 2}, display.firstRow(), 2);
    check(text(prediction, 0) == "$ かん" && prediction.composition.glyphs.size() == 2 && prediction.composition.caretColumn == 6,
        "composition is drawn before the shell echoes it");
    check(line(display, 0) == "$", "prediction never changes the displayed buffer");

    model.feed("かんじ"); display.changed(); display.update(model, 0, 1);
    prediction = display.predictComposition({u"漢字", {}, 2}, display.firstRow(), 2);
    check(text(prediction, 0) == "$ 漢字", "a shorter conversion hides the previous echo up to the cursor");

    TerminalModel wide(10, 2); TerminalDisplay half;
    wide.feed("$ ab日本\x1b[1;3H"); half.update(wide, 0, 0, true);
    prediction = half.predictComposition({u"xyz", {}, 3}, half.firstRow(), 2);
    check(text(prediction, 0) == "$ xyz 本", "overwriting half of a wide glyph clears its other half");

    TerminalModel edge(5, 3); TerminalDisplay wrap;
    edge.feed("abc"); wrap.update(edge, 0, 0, true);
    prediction = wrap.predictComposition({u"X日", {}, 2}, wrap.firstRow(), 3);
    check(text(prediction, 0) == "abcX" && text(prediction, 1) == "日" && prediction.composition.glyphs[1].row == 1,
        "a wide glyph at the edge wraps with padding like the terminal");

    TerminalModel bottom(5, 2); TerminalDisplay full;
    bottom.feed("\r\nabc"); full.update(bottom, 0, 0, true);
    check(full.predictComposition({u"日本", {}, 2}, full.firstRow() + 1, 3).cells.empty(), "a prediction that would scroll is not drawn");
    check(full.predictComposition({u"日", {}, 1}, full.firstRow() - 1, 0).cells.empty(), "an anchor outside the screen is not drawn");
}
int main() {
    try { textTests(); terminalTests(); terminalTitleTests(); terminalNotificationErrorTests(); terminalDisplayTests(); terminalInputTests(); terminalScrollTests(); terminalCopyTests(); terminalSelectionScrollTests(); terminalWrapMetadataTests(); compositionEditTests(); echoedCompositionTests(); predictedCompositionTests(); std::cout << "Text and terminal core tests passed.\n"; return EXIT_SUCCESS; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
