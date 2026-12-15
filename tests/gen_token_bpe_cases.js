// Generates token_bpe_test.cc: the expected token counts are the reference
// BpeTokenEstimator (packages/agent-modules/context-manager/src/token-estimator.ts,
// transpiled as-is) on gpt-tokenizer's o200k_base, the versions pinned by
// minimax-code. Usage:
//   REF_ROOT=/path/to/minimax-code GPT_TOKENIZER=/path/to/gpt-tokenizer \
//   NODE_PATH=/path/with/typescript/node_modules \
//   node gen_token_bpe_cases.js /path/to/minimax-code-cpp/tests/token_bpe_test.cc
'use strict';
const fs = require('fs');
const path = require('path');
const ts = require('typescript');
const REF_ROOT = process.env.REF_ROOT || '/data/bingochen/minimax-code';
const GPT = process.env.GPT_TOKENIZER || '/tmp/gpt-tok/package';
// The CommonJS build of gpt-tokenizer (its package exports map is not used by require of a path).
const gptRequire = (subpath) => require(path.join(GPT, 'cjs', subpath + '.js'));
const source = fs.readFileSync(
  path.join(REF_ROOT, 'packages/agent-modules/context-manager/src/token-estimator.ts'), 'utf8')
  .replace(/'node:buffer'/g, "'buffer'").replace(/'node:crypto'/g, "'crypto'")
  .replace("import type { ContextCompactionSummaryMessage } from './types.js';",
    'type ContextCompactionSummaryMessage = any;');
const js = ts.transpileModule(source, {
  compilerOptions: { target: ts.ScriptTarget.ES2019, module: ts.ModuleKind.CommonJS } }).outputText;
const estimatorModule = { exports: {} };
const req = (name) => (name.startsWith('gpt-tokenizer/') ? gptRequire(name.slice('gpt-tokenizer/'.length)) : require(name));
new Function('exports', 'require', 'module', js)(estimatorModule.exports, req, estimatorModule);
const estimator = new estimatorModule.exports.BpeTokenEstimator();
const estimate = (text) => estimator.estimateTextTokens(text);

// Builds the comparison cases and their expected counts from the reference
// BpeTokenEstimator (transpiled from packages/agent-modules/context-manager/src/token-estimator.ts).

const cases = [];
const add = (text) => cases.push(text);

// English prose, code, JSON, paths.
add('The quick brown fox jumps over the lazy dog.');
add('function add(a: number, b: number): number { return a + b; }');
add('{"name": "minimax", "tokens": [1, 2, 3], "ok": true}');
add('/data/bingochen/minimax-code-cpp/src/agent-modules/context-manager/manager.cc');
add('npm install --save-dev typescript@5.4.2 && echo "done"');
add('const re = /\\p{L}+/gu; // regex with unicode classes');
add('Error: ENOENT: no such file or directory, open \'/tmp/x\'');
add('  indented\n\tcode\n    block\n');
add('line one\r\nline two\r\n\r\nline three');
// CJK, Japanese, Korean, emoji, marks.
add('你好，世界！这是一个中文句子，用于检查上下文压缩的估算。');
add('日本語のテキストです。ひらがなとカタカナと漢字が混ざっています。');
add('한국어 문장입니다. 안녕하세요 세계.');
add('emoji 🙂🙂🙂 and 👨‍👩‍👧‍👦 family ZWJ sequence 🇯🇵 flags');
add('combining e\u0301 a\u0308 n\u0303 and Hangul \u1100\u1161\u11A8');
add('mixed 中英 mix with English words and 数字 12345 and 符号 !@#');
add('全角　空格　和　中文　标点：“引号”、（括号）。');
add('Ⅻ roman numerals ⅰⅱⅲ and fractions ½ ¾ and superscripts ²³');
// Whitespace.
add('   ');
add('\n\n\n');
add(' \t \r\n ');
add('a \u00a0 b \u3000 c \u2003 d \u200b e \ufeff f');
add('trailing spaces     ');
add('word   \n   next');
// Contractions and apostrophes.
add("don't I'm we'll they've you're she'd it's");
add("DON'T I'M WE'LL THEY'VE YOU'RE SHE'D IT'S");
add("It'S rock'n'roll 'quoted' ''double''");
add("can't won't shouldn't 'll 're 've 'd 'm 't 's");
// Numbers and digits.
add('1234567890 3.14159 0xFF 1e-9 1,000,000');
add('١٢٣٤٥ ٠١٢ ۱۲۳ Arabic-Indic digits');
add('9'.repeat(10));
add('年份 2026年12月14日 13:05:59');
// Special-token literals (allowedSpecial 'all' counts them as one token).
add('<|endoftext|>');
add('a<|im_start|>user\nhi<|im_end|>b');
add('<|fim_prefix|>def f():<|fim_suffix|>return 1<|fim_middle|>');
add('<|endoftext|><|endoftext|>x<|endofprompt|>');
add('not special: <|im_start| and <|end|> and <|startoftext|>');
// Symbols and punctuation runs.
add('!!!???...,,,;;;:::');
add('=> -> == != <= >= && || ?? ?. :: // /* */ <!-- -->');
add('⭐⭐⭐⭐⭐⭐⭐⭐');
add('────────────────────────────────────────');
add('``` \n```python\nprint("hi")\n```\n');
add('# Title\n\n- item one\n- item **bold** `code`\n> quote');
// Mixed structural text similar to a transcript.
add('[user]\nPlease fix the bug in src/main.cc at line 42.\n\n[assistant]\nSure. Reading the file now.\n\n[tool call] read {"path":"src/main.cc"}');
add('Ünïcödé Ça va? Schön, naïve façade, coöperate, Ελληνικά, Русский текст, עברית, العربية');
add('path/with/slashes/and-dashes_and_underscores.tar.gz');
// Longer texts: UTF-16 length above 256, letter runs above 4096 code points.
add('The quick brown fox jumps over the lazy dog. '.repeat(8));
add('中文句子重复。'.repeat(80));
add('a'.repeat(5000));
add('a'.repeat(4096));
add('ab'.repeat(2100));
add('x'.repeat(4000) + ' ' + 'y'.repeat(200));
add(' '.repeat(600));
add('\n'.repeat(300));
add('⭐'.repeat(1000));
add('!'.repeat(700) + 'word');
add('9'.repeat(3000));
add('Words and numbers 1234 '.repeat(120));
add('é'.repeat(3000) + 'end');
add('😀'.repeat(300));
add(('const value' + ' = compute(argument);\n').repeat(60));

// Seeded random texts over a mixed pool (ASCII, CJK, emoji, marks, whitespace,
// symbols, digits, special-token fragments) for broader coverage.
let seed = 20260514;
const rand = () => {
  seed = (seed * 1103515245 + 12345) & 0x7fffffff;
  return seed / 0x7fffffff;
};
const pool = ['a', 'Z', 'k', 'é', 'ß', 'Ж', '中', '文', 'あ', '가', '1', '7', '٣', '²',
  ' ', ' ', '  ', '\t', '\n', '\r\n', '\u3000', '\u00a0', '\u200b',
  "'", "'s", "'ll", '.', ',', '!', '?', '/', '-', '_', '=>', '{', '}', '"', '\\',
  '\u0301', '\u0308', '🙂', '⭐', '👨‍👩‍👧', '𝒜', '<|', '|>', 'endoftext', '<|im_start|>',
  '<|endoftext|>', '<|endofprompt|>', 'im_end', '</', '>', '\u2028', '\ufeff'];
for (let k = 0; k < 400; k += 1) {
  const length = 1 + Math.floor(rand() * 60);
  let text = '';
  for (let j = 0; j < length; j += 1) text += pool[Math.floor(rand() * pool.length)];
  add(text);
}

const expected = cases.map((text) => estimate(text));
const direct = gptRequire('encoding/o200k_base');
// Sanity: the wrapper equals the raw counter when the text is short.
cases.forEach((text, i) => {
  if (text.length <= 256) {
    const raw = direct.countTokens(text, { allowedSpecial: 'all' });
    if (raw !== expected[i]) throw new Error('wrapper/raw mismatch on case ' + i);
  }
});

'use strict';
// Octal escapes (exactly three digits) keep the bytes unambiguous.
function cstr(text) {
  const bytes = Buffer.from(text, 'utf8');
  let out = '';
  for (const b of bytes) {
    if (b === 0x22) out += '\\"';
    else if (b === 0x5c) out += '\\\\';
    else if (b === 0x3f) out += '\\077';
    else if (b >= 0x20 && b < 0x7f) out += String.fromCharCode(b);
    else out += '\\' + b.toString(8).padStart(3, '0');
  }
  return '"' + out + '"';
}
const lines = [];
lines.push('// Expected token counts come from the reference BpeTokenEstimator');
lines.push('// (packages/agent-modules/context-manager/src/token-estimator.ts, transpiled as-is)');
lines.push('// running on gpt-tokenizer@3.4.0 o200k_base, the version pinned by');
lines.push('// minimax-code/pnpm-lock.yaml. Each case is the UTF-8 text and its count.');
lines.push('// Generated; do not edit by hand.');
lines.push('');
lines.push('#include <cstdint>');
lines.push('');
lines.push('#include <string>');
lines.push('#include <vector>');
lines.push('');
lines.push('#include <gtest/gtest.h>');
lines.push('');
lines.push('#include "agent-modules/context-manager/o200k_bpe.h"');
lines.push('#include "agent-modules/context-manager/token_estimator.h"');
lines.push('');
lines.push('namespace mcode::agent_modules::context_manager {');
lines.push('namespace {');
lines.push('');
lines.push('struct OracleCase {');
lines.push('  std::string text;');
lines.push('  std::int64_t expected;');
lines.push('};');
lines.push('');
lines.push('const std::vector<OracleCase>& OracleCases() {');
lines.push('  static const std::vector<OracleCase> cases = {');
cases.forEach((text, i) => {
  lines.push(`      {${cstr(text)}, ${expected[i]}},`);
});
lines.push('  };');
lines.push('  return cases;');
lines.push('}');
lines.push('');
lines.push('}  // namespace');
lines.push('');
lines.push('TEST(O200kBpeOracleTest, EveryCaseMatchesTheReferenceCount) {');
lines.push('  for (const OracleCase& test : OracleCases()) {');
lines.push('    EXPECT_EQ(EstimateTextTokens(test.text), test.expected)');
lines.push('        << "text of " << test.text.size() << " bytes starting with \'"');
lines.push('        << test.text.substr(0, 24) << "\'";');
lines.push('  }');
lines.push('}');
lines.push('');
lines.push('TEST(O200kBpeOracleTest, ShortTextsAreCountedByTheLibraryCounter) {');
lines.push('  // Below the bounded-run thresholds the estimate is gpt-tokenizer countTokens.');
lines.push('  for (const OracleCase& test : OracleCases()) {');
lines.push('    if (test.text.size() > 256) continue;');
lines.push('    EXPECT_EQ(o200k::CountTokens(test.text), test.expected);');
lines.push('  }');
lines.push('}');
lines.push('');
lines.push('}  // namespace mcode::agent_modules::context_manager');
fs.writeFileSync(process.argv[2], lines.join('\n') + '\n');
console.log('wrote', cases.length);
