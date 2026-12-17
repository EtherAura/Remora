"""Offline test: Remora never opens an FFmpeg demuxer of its own choosing.

The mirror's Recorder only muxes (avformat_alloc_output_context2), so nothing under src/ may open
an input or look a demuxer up: avformat_open_input, av_find_input_format, av_probe_input_* and
av_demuxer_iterate are refused there. The one tool that does demux,
vendor/host-prereqs/nvdec-vaapi/decode-test-client.c, must hand every avformat_open_input call an
options dictionary carrying a format_whitelist, and that whitelist must leave FFmpeg's network and
manifest demuxers (dash, hls) out of reach whatever the path given to it holds.

Standard library only; reads the sources relative to the repository root.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'src'
CLIENT = ROOT / 'vendor/host-prereqs/nvdec-vaapi/decode-test-client.c'

SOURCE_SUFFIXES = {'.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'}
DEMUX_CALL = re.compile(
    r'\b(avformat_open_input|av_find_input_format|av_probe_input_\w+|av_demuxer_iterate)\s*\(')
OPEN_CALL = re.compile(r'\bavformat_open_input\s*\(')
WHITELIST_SET = re.compile(
    r'\bav_dict_set\s*\(\s*&\s*(\w+)\s*,\s*"format_whitelist"\s*,\s*"([^"]*)"')
FORBIDDEN_DEMUXERS = ('dash', 'hls')
NULL_ARGS = {'NULL', 'nullptr', '0', '(void*)0', '(void *)0'}


def strip_comments(text):
    """Blank out // and /* */ comments, keeping string and char literals and line structure."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in '"\'':
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith('//', i):
            j = text.find('\n', i)
            i = n if j < 0 else j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            end = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:end]))
            i = end
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def demux_calls(text):
    """Names of every input-opening or demuxer-lookup call in a C/C++ source."""
    return [m.group(1) for m in DEMUX_CALL.finditer(strip_comments(text))]


def call_args(text, open_paren):
    """Top-level arguments of the call whose '(' is at open_paren, or None if unbalanced."""
    depth, args, cur = 0, [], []
    i = open_paren
    while i < len(text):
        c = text[i]
        if c in '"\'':
            j = i + 1
            while j < len(text) and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            cur.append(text[i:j + 1])
            i = j + 1
            continue
        if c in '([{':
            depth += 1
            if depth == 1:
                i += 1
                continue
        elif c in ')]}':
            depth -= 1
            if depth == 0:
                args.append(''.join(cur).strip())
                return args
        elif c == ',' and depth == 1:
            args.append(''.join(cur).strip())
            cur = []
            i += 1
            continue
        cur.append(c)
        i += 1
    return None


def client_problems(text):
    """Every way the client's input opening fails the rule; empty when it holds."""
    code = strip_comments(text)
    problems = []
    whitelists = {}
    for m in WHITELIST_SET.finditer(code):
        whitelists.setdefault(m.group(1), []).append(m.group(2))
    if not whitelists:
        problems.append('no av_dict_set(&opts, "format_whitelist", "...") in the client')
    for name, values in whitelists.items():
        for value in values:
            entries = [e.strip().lower() for e in value.split(',')]
            if not any(entries):
                problems.append(f'format_whitelist on {name} is empty')
            for e in entries:
                for bad in FORBIDDEN_DEMUXERS:
                    if bad in e:
                        problems.append(f'format_whitelist on {name} allows {e!r}')
    calls = list(OPEN_CALL.finditer(code))
    if not calls:
        problems.append('no avformat_open_input call found in the client')
    for m in calls:
        line = code.count('\n', 0, m.start()) + 1
        args = call_args(code, m.end() - 1)
        if args is None or len(args) != 4:
            problems.append(f'line {line}: avformat_open_input does not take four arguments')
            continue
        opts = args[3].replace(' ', '')
        if opts in NULL_ARGS or not opts:
            problems.append(f'line {line}: avformat_open_input gets no options dictionary')
            continue
        var = opts.lstrip('&')
        if var not in whitelists:
            problems.append(f'line {line}: options {args[3]!r} carry no format_whitelist')
    return problems


class ScannerSelfCheck(unittest.TestCase):
    """The scanner can fail: each rule is shown catching a fake source."""

    GOOD_CLIENT = (
        'static int open_input(AVFormatContext **fc, const char *path) {\n'
        '   AVDictionary *opts = NULL;\n'
        '   int err = av_dict_set(&opts, "format_whitelist", "h264,hevc,mov", 0);\n'
        '   if (err >= 0) err = avformat_open_input(fc, path, NULL, &opts);\n'
        '   av_dict_free(&opts);\n'
        '   return err;\n'
        '}\n')

    def test_src_open_input_is_caught(self):
        self.assertEqual(demux_calls('void f() { avformat_open_input(&fc, p, NULL, NULL); }'),
                         ['avformat_open_input'])

    def test_src_find_input_format_is_caught(self):
        self.assertEqual(demux_calls('auto *f = av_find_input_format ("dash");'),
                         ['av_find_input_format'])

    def test_src_probe_and_iterate_are_caught(self):
        self.assertEqual(demux_calls('av_probe_input_buffer2(pb, &f, u, 0, 0, 0); '
                                     'av_demuxer_iterate(&it);'),
                         ['av_probe_input_buffer2', 'av_demuxer_iterate'])

    def test_src_call_split_over_lines_is_caught(self):
        self.assertEqual(demux_calls('avformat_open_input\n  (&fc, p, NULL, NULL);'),
                         ['avformat_open_input'])

    def test_src_comment_mentions_are_ignored(self):
        self.assertEqual(demux_calls('// never avformat_open_input(...)\n'
                                     '/* nor av_find_input_format("x") */\n'
                                     'avformat_alloc_output_context2(&f, 0, 0, p);'), [])

    def test_src_longer_names_are_not_calls(self):
        self.assertEqual(demux_calls('my_avformat_open_input_wrapper(x); '
                                     'avformat_open_inputs(y);'), [])

    def test_good_client_passes(self):
        self.assertEqual(client_problems(self.GOOD_CLIENT), [])

    def test_whitelist_with_dash_is_caught(self):
        bad = self.GOOD_CLIENT.replace('"h264,hevc,mov"', '"h264,dash,mov"')
        self.assertTrue(any("'dash'" in p for p in client_problems(bad)))

    def test_whitelist_with_hls_is_caught(self):
        bad = self.GOOD_CLIENT.replace('"h264,hevc,mov"', '"hls,h264"')
        self.assertTrue(any("'hls'" in p for p in client_problems(bad)))

    def test_whitelist_with_dash_manifest_demuxer_is_caught(self):
        bad = self.GOOD_CLIENT.replace('"h264,hevc,mov"', '"mov,webm_dash_manifest"')
        self.assertTrue(any('dash' in p for p in client_problems(bad)))

    def test_empty_whitelist_is_caught(self):
        bad = self.GOOD_CLIENT.replace('"h264,hevc,mov"', '""')
        self.assertTrue(any('empty' in p for p in client_problems(bad)))

    def test_null_options_are_caught(self):
        bad = self.GOOD_CLIENT.replace('NULL, &opts)', 'NULL, NULL)')
        self.assertTrue(any('no options dictionary' in p for p in client_problems(bad)))

    def test_second_open_without_options_is_caught(self):
        bad = self.GOOD_CLIENT + 'int g(void) { return avformat_open_input(&fc, "x", NULL, NULL); }\n'
        self.assertEqual(len(client_problems(bad)), 1)

    def test_options_without_whitelist_are_caught(self):
        bad = self.GOOD_CLIENT.replace('NULL, &opts)', 'NULL, &other)')
        self.assertTrue(any('carry no format_whitelist' in p for p in client_problems(bad)))

    def test_missing_whitelist_is_caught(self):
        bad = self.GOOD_CLIENT.replace('"format_whitelist"', '"probesize"')
        self.assertTrue(any('no av_dict_set' in p for p in client_problems(bad)))

    def test_whitelist_only_in_a_comment_is_caught(self):
        bad = self.GOOD_CLIENT.replace(
            '   int err = av_dict_set(&opts, "format_whitelist", "h264,hevc,mov", 0);\n',
            '   /* av_dict_set(&opts, "format_whitelist", "h264", 0); */ int err = 0;\n')
        self.assertTrue(client_problems(bad))

    def test_client_without_open_call_is_caught(self):
        bad = self.GOOD_CLIENT.replace('avformat_open_input', 'avformat_open_output')
        self.assertTrue(any('no avformat_open_input' in p for p in client_problems(bad)))


class TrackedSources(unittest.TestCase):

    def test_src_never_opens_a_demuxer(self):
        self.assertTrue(SRC.is_dir(), f'{SRC} is not a directory')
        found = []
        scanned = 0
        for path in sorted(SRC.rglob('*')):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            scanned += 1
            for name in demux_calls(path.read_text(encoding='utf-8', errors='replace')):
                found.append(f'{path.relative_to(ROOT)}: {name}')
        self.assertGreater(scanned, 0, 'no C/C++ sources found under src/')
        self.assertEqual(found, [], 'src/ must not open an FFmpeg input or look up a demuxer')

    def test_recorder_only_muxes(self):
        text = strip_comments((SRC / 'mirror/Recorder.cpp').read_text(encoding='utf-8'))
        self.assertIn('avformat_alloc_output_context2', text)

    def test_decode_test_client_whitelists_its_demuxers(self):
        self.assertTrue(CLIENT.is_file(), f'{CLIENT} is missing')
        text = CLIENT.read_text(encoding='utf-8')
        self.assertEqual(client_problems(text), [])


if __name__ == '__main__':
    unittest.main(verbosity=2)
