// License texts come hard-wrapped at 65–80 columns; on a phone every other line would break again after a word or two.
// reflow() joins the lines of one paragraph so the page can wrap them to its own width. Only line breaks, indentation
// and the comment marks of a text copied out of a source file are dropped; its words are never touched.
export interface LicenseBlock {
  text: string;
  indent: number;                                // columns before the first line
  gap: boolean;                                  // an empty line comes before it
  kind: 'text' | 'table' | 'rule';               // table: columns lined up with spaces; rule: a line of = or -
}

const MARKS = [/^\s*\/\/+(?= |$)/, /^\s*\*(?= |$)/, /^\s*#(?= |$)/];
const RULE = /^([=\-*_~])\1{7,}$/;
const ITEM = /^(?:\(?(?:\d{1,2}(?:\.\d+)*|[a-zA-Z]|[ivx]{2,4})[.)]|\d+\.\d+|[-*•])\s/;
const CREDIT = /^(?:copyright\b.*\d{4}|\(c\)|©)/i;
/** A line set in further than this was centred on 80 columns: a heading, never part of a paragraph. */
export const CENTRED = 12;
const COLUMNS = 80, NARROWEST = 60, SLACK = 8;

function lines(text: string): string[] {
  const all = text.replace(/\r\n?/g, '\n').split('\n'), written = all.filter(line => line.trim());
  const mark = MARKS.find(pattern => written.filter(line => pattern.test(line)).length >= written.length * .9);
  return all.map(line => (mark ? line.replace(mark, '') : line).replace(/\t/g, '    ').trimEnd());
}

export function reflow(text: string): LicenseBlock[] {
  const blocks: LicenseBlock[] = [];
  const indentOf = (line: string) => line.length - line.trimStart().length;
  let paragraph: string[] = [];
  const flush = () => {
    const width = Math.min(COLUMNS, Math.max(NARROWEST, ...paragraph.map(line => line.length)));
    let last: LicenseBlock | null = null, hanging = 0, count = 0;
    paragraph.forEach((line, index) => {
      const words = line.trimStart(), indent = indentOf(line), previous = paragraph[index - 1];
      const kind = RULE.test(words) ? 'rule' : /\S {3,}\S/.test(words) ? 'table' : 'text';
      // A line was wrapped, not ended, when the next word would not have fitted behind it.
      const wrapped = !!previous && previous.length + 1 + words.split(' ', 1)[0].length > width - SLACK;
      // The second line sets the paragraph's left edge: under the first, or beside a list item's mark.
      const aligned = !!last && (count > 1 ? indent === hanging : indent <= last.indent || ITEM.test(last.text));
      if (last && last.kind === 'text' && kind === 'text' && last.indent <= CENTRED && wrapped && aligned && !ITEM.test(words) && !CREDIT.test(words)) {
        last.text += ` ${words}`; hanging = indent; count++;
      } else {
        last = { text: words, indent, gap: index === 0 && blocks.length > 0, kind }; count = 1;
        blocks.push(last);
      }
    });
    paragraph = [];
  };
  for (const line of lines(text)) if (line) paragraph.push(line); else if (paragraph.length) flush();
  if (paragraph.length) flush();
  // A text indented as a whole starts at the edge.
  const edge = Math.min(...blocks.map(block => block.indent));
  return blocks.map(block => ({ ...block, indent: block.indent - edge }));
}
