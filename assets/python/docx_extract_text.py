
import json
import re
import site
import sys
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path


def emit(obj, code=0):
    print(json.dumps(obj, indent=2, ensure_ascii=False))
    raise SystemExit(code)


def is_relative_to(child, parent):
    try:
        child.relative_to(parent)
        return True
    except Exception:
        return False


def safe_name(name):
    cleaned = re.sub(r'[^A-Za-z0-9._-]+', '_', name).strip('._-')
    return cleaned or 'docx_extract_text'


def unique_path(folder, filename):
    path = folder / filename
    if not path.exists():
        return path
    stem = path.stem
    suffix = path.suffix
    for i in range(2, 1000):
        candidate = folder / f"{stem}_{i}{suffix}"
        if not candidate.exists():
            return candidate
    return folder / f"{stem}_latest{suffix}"


def load_docx_module():
    errors = []

    def try_import():
        try:
            import docx
            return docx
        except Exception as ex:
            errors.append('python-docx: ' + str(ex))
            return None

    mod = try_import()
    if mod is not None:
        return mod, errors

    # PythonRunner launches helpers with -I for a safer default.  That
    # hides per-user site packages on many Windows installs.  Re-enable
    # the user site for this fixed helper so `py -3 -m pip install --user
    # python-docx` works.
    try:
        user_site = getattr(site, 'USER_SITE', None)
        if user_site:
            site.addsitedir(user_site)
    except Exception as ex:
        errors.append('user-site enable failed: ' + str(ex))

    mod = try_import()
    return mod, errors



W_NS = 'http://schemas.openxmlformats.org/wordprocessingml/2006/main'
W_TAG = '{' + W_NS + '}'


def local_name(tag):
    if not isinstance(tag, str):
        return ''
    if tag.startswith('{'):
        return tag.rsplit('}', 1)[-1]
    return tag


def word_attr(el, name):
    return el.attrib.get(W_TAG + name) or el.attrib.get(name) or ''


def paragraph_style_id(p_el):
    ppr = p_el.find(W_TAG + 'pPr')
    if ppr is None:
        return ''
    pstyle = ppr.find(W_TAG + 'pStyle')
    if pstyle is None:
        return ''
    return word_attr(pstyle, 'val')


def heading_level_from_style_id(style_id):
    if not style_id:
        return 0
    compact = re.sub(r'[^a-z0-9]+', '', style_id.lower())
    if compact == 'title':
        return 1
    if compact == 'subtitle':
        return 2
    m = re.match(r'heading([1-9])$', compact)
    if m:
        return min(int(m.group(1)), 6)
    return 0


MC_NS_FALLBACK = 'Fallback'


def iter_text_nodes(el):
    # Depth-first walk of a paragraph's descendants in document order.
    # Skips deleted text, field instructions, and the mc:Fallback copy of
    # an mc:AlternateContent drawing (Word stores a text box twice: once
    # under mc:Choice and once under mc:Fallback, so walking both would
    # duplicate its text).
    for child in el:
        name = local_name(child.tag)
        if name in ('delText', 'instrText', 'delInstrText'):
            continue
        if name == MC_NS_FALLBACK:
            continue
        yield child
        yield from iter_text_nodes(child)


def paragraph_text_from_xml(p_el):
    parts = []
    for el in iter_text_nodes(p_el):
        name = local_name(el.tag)
        if name == 't':
            parts.append(el.text or '')
        elif name in ('tab', 'ptab'):
            parts.append('\t')
        elif name in ('br', 'cr'):
            parts.append('\n')
        elif name == 'noBreakHyphen':
            parts.append('-')
    return ''.join(parts).strip()


# Block-level wrappers that Word puts around paragraphs, tables, rows and
# cells without changing what they mean: content controls (w:sdt, whose
# children live in w:sdtContent) and custom XML markup (w:customXml).
# Every walker below looks through them so filled-in template fields and
# whole sections inside a control are not silently dropped.
def _wrapper_children(el):
    name = local_name(el.tag)
    if name == 'sdt':
        content = el.find(W_TAG + 'sdtContent')
        return list(content) if content is not None else []
    if name == 'customXml':
        return list(el)
    return None


def iter_block_items(container):
    # Yields the w:p and w:tbl block items of a body, cell, or content
    # control, in document order.  Works on both ElementTree and lxml
    # (python-docx) elements and never modifies the tree.
    return _walk(list(container), ('p', 'tbl'))


def _iter_direct(container, wanted):
    return _walk(list(container), (wanted,))


def _walk(children, wanted):
    for child in children:
        if local_name(child.tag) in wanted:
            yield child
            continue
        inner = _wrapper_children(child)
        if inner is not None:
            yield from _walk(inner, wanted)


def iter_table_rows(tbl_el):
    # Direct rows of THIS table only (never rows of a nested table).
    return _iter_direct(tbl_el, 'tr')


def iter_row_cells(tr_el):
    return _iter_direct(tr_el, 'tc')


def cell_grid_span(tc_el):
    tcpr = tc_el.find(W_TAG + 'tcPr')
    if tcpr is None:
        return 1
    span = tcpr.find(W_TAG + 'gridSpan')
    if span is None:
        return 1
    try:
        return max(1, int(word_attr(span, 'val') or '1'))
    except ValueError:
        return 1


def nested_table_text(tbl_el):
    # A table inside a table cell is rendered once, inside its owning
    # cell: cells joined with " / ", rows with " <br> ".
    rows = []
    for tr in iter_table_rows(tbl_el):
        cells = [cell_text(tc).strip() for tc in iter_row_cells(tr)]
        cells = [c for c in cells if c]
        if cells:
            rows.append(' / '.join(cells))
    return ' <br> '.join(rows)


def cell_text(tc_el):
    parts = []
    for item in iter_block_items(tc_el):
        if local_name(item.tag) == 'p':
            t = paragraph_text_from_xml(item)
            if t:
                parts.append(md_escape(t).replace('|', '\\|'))
        else:
            t = nested_table_text(item)
            if t:
                parts.append(t)
    return ' <br> '.join(parts) if parts else ' '


def table_rows_from_xml(tbl_el):
    rows = []
    for tr in iter_table_rows(tbl_el):
        cells = []
        for tc in iter_row_cells(tr):
            cells.append(cell_text(tc))
            # A merged cell keeps the columns aligned with blank
            # placeholders instead of repeating its text.
            cells.extend([' '] * (cell_grid_span(tc) - 1))
        if cells:
            rows.append(cells)
    return rows


def render_xml_table(tbl_el, out):
    rows = table_rows_from_xml(tbl_el)
    if not rows:
        return
    width = max(len(r) for r in rows)
    header = [(rows[0][i] if i < len(rows[0]) else ' ') for i in range(width)]
    out.append('| ' + ' | '.join(header) + ' |')
    out.append('|' + '|'.join([' --- '] * width) + '|')
    for r in rows[1:]:
        row_cells = [(r[i] if i < len(r) else ' ') for i in range(width)]
        out.append('| ' + ' | '.join(row_cells) + ' |')
    out.append('')


def render_body(body, style_names, out):
    # Shared by the python-docx and fallback paths so both backends see
    # the same content.  style_names maps a paragraph styleId to its
    # style name ("Heading1" -> "heading 1"); missing ids fall back to
    # the styleId heuristic.
    counts = {'paragraphs': 0, 'tables': 0, 'headings': 0}
    prev_was_blank = True
    for item in iter_block_items(body):
        if local_name(item.tag) == 'p':
            counts['paragraphs'] += 1
            text = md_escape(paragraph_text_from_xml(item))
            style_id = paragraph_style_id(item)
            style_name = style_names.get(style_id, '')
            level = heading_level(style_name) or heading_level_from_style_id(style_id)
            marker = list_marker(style_name)
            if level > 0 and text:
                counts['headings'] += 1
                if not prev_was_blank:
                    out.append('')
                out.append('#' * level + ' ' + text)
                out.append('')
                prev_was_blank = True
            elif marker is not None and text:
                out.append(marker + text)
                prev_was_blank = False
            elif text:
                out.append(text)
                out.append('')
                prev_was_blank = True
            elif not prev_was_blank:
                out.append('')
                prev_was_blank = True
        else:
            counts['tables'] += 1
            if not prev_was_blank:
                out.append('')
            render_xml_table(item, out)
            prev_was_blank = True
        # Sections (w:sectPr) and other non-content elements are skipped.
    return counts


def style_names_from_styles_xml(xml_bytes):
    names = {}
    if not xml_bytes:
        return names
    try:
        root = ET.fromstring(xml_bytes)
    except Exception:
        return names
    for st in root.iter(W_TAG + 'style'):
        sid = word_attr(st, 'styleId')
        name_el = st.find(W_TAG + 'name')
        if sid and name_el is not None:
            names[sid] = word_attr(name_el, 'val')
    return names


def extract_docx_fallback(target, word_dir, cwd, size_bytes):
    try:
        with zipfile.ZipFile(target, 'r') as zf:
            xml_bytes = zf.read('word/document.xml')
            try:
                styles_bytes = zf.read('word/styles.xml')
            except KeyError:
                styles_bytes = b''
    except KeyError:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'DOCX fallback could not find word/document.xml', 'path': str(target)}, 8)
    except Exception as ex:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'DOCX fallback could not open ZIP/XML content: ' + str(ex), 'path': str(target)}, 8)

    try:
        root = ET.fromstring(xml_bytes)
    except Exception as ex:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'DOCX fallback could not parse document XML: ' + str(ex), 'path': str(target)}, 8)

    body = root.find(W_TAG + 'body')
    if body is None:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'DOCX fallback could not locate document body', 'path': str(target)}, 8)

    out = []
    out.append(f'# Extracted DOCX Text: {target.name}')
    out.append('')
    out.append('Generated by LlamaBoss controlled Python backend (`docx_extract_text`).')
    out.append('')
    out.append('> Note: Used the built-in DOCX fallback extractor because `python-docx` is not installed. Text and basic tables are extracted, but advanced Word formatting may be simplified.')
    out.append('')
    out.append('## Summary')
    out.append('')
    out.append(f'- Input file: `{target}`')
    out.append(f'- File size: {size_bytes} bytes')
    out.append('- Extractor: built-in ZIP/XML fallback')
    out.append('')
    out.append('## Content')
    out.append('')

    counts = render_body(body, style_names_from_styles_xml(styles_bytes), out)
    paragraph_count = counts['paragraphs']
    table_count = counts['tables']
    heading_count = counts['headings']

    word_dir.mkdir(parents=True, exist_ok=True)
    output_name = safe_name(target.stem) + '_extracted_text.md'
    output_path = unique_path(word_dir, output_name)
    output_text = '\n'.join(out).rstrip() + '\n'
    output_path.write_text(output_text, encoding='utf-8')

    emit({
        'ok': True,
        'helper': 'docx_extract_text',
        'input_path':       str(target),
        'output_path':      str(output_path),
        'output_filename':  output_path.name,
        'cwd':              str(cwd),
        'word_dir':         str(word_dir),
        'file_size_bytes':  size_bytes,
        'paragraph_count':  paragraph_count,
        'heading_count':    heading_count,
        'table_count':      table_count,
        'extracted_char_count': len(output_text),
        'extractor':        'builtin_zip_xml_fallback',
        'fallback_used':    True,
    })


def heading_level(style_name):
    # python-docx exposes built-in heading styles as "Heading 1" through
    # "Heading 9".  Title and Subtitle map to # and ## by convention so
    # the extracted Markdown reads naturally for typical Word templates.
    if not style_name:
        return 0
    name = style_name.strip()
    lower = name.lower()
    if lower == 'title':
        return 1
    if lower == 'subtitle':
        return 2
    m = re.match(r'^heading\s+(\d+)$', lower)
    if m:
        try:
            n = int(m.group(1))
            if 1 <= n <= 9:
                return min(n, 6)  # Markdown caps at h6
        except Exception:
            return 0
    return 0


def list_marker(style_name):
    if not style_name:
        return None
    lower = style_name.lower()
    if 'list bullet' in lower or 'bulleted list' in lower:
        return '- '
    if 'list number' in lower or 'numbered list' in lower:
        return '1. '
    if lower.startswith('list paragraph'):
        # Generic list paragraph — bullet is the safer default
        return '- '
    return None


def md_escape(s):
    if s is None:
        return ''
    return s.replace('\x00', '')


def main():
    if len(sys.argv) != 3:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'docx_extract_text expects exactly two internal arguments: input path and fixed output directory'}, 2)

    cwd = Path.cwd().resolve()
    raw_arg = sys.argv[1]
    word_dir = Path(sys.argv[2]).resolve()

    target = Path(raw_arg)
    if not target.is_absolute():
        target = cwd / target
    target = target.resolve()


    if target.suffix.lower() not in ('.docx', '.docm'):
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'Only .docx or .docm files are supported by docx_extract_text', 'path': str(target)}, 4)

    if not target.exists() or not target.is_file():
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'File not found', 'path': str(target)}, 5)

    max_file_bytes = 50 * 1024 * 1024
    size_bytes = target.stat().st_size
    if size_bytes > max_file_bytes:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'DOCX is larger than the first-phase 50 MB safety cap', 'path': str(target), 'file_size_bytes': size_bytes}, 7)

    docx_mod, import_errors = load_docx_module()
    if docx_mod is None:
        extract_docx_fallback(target, word_dir, cwd, size_bytes)

    try:
        doc = docx_mod.Document(str(target))
    except Exception as ex:
        emit({'ok': False, 'helper': 'docx_extract_text', 'error': 'Could not open DOCX: ' + str(ex), 'path': str(target)}, 6)

    # python-docx parses the package; the body is walked with the same
    # XML renderer the fallback uses, so both backends return the same
    # text (content controls, nested tables, merged cells).  Style names
    # come from python-docx's style table.
    body = doc.element.body
    style_names = {}
    try:
        for st in doc.styles:
            sid = getattr(st, 'style_id', None)
            if sid:
                style_names[sid] = st.name or ''
    except Exception:
        style_names = {}
    out = []
    out.append(f'# Extracted DOCX Text: {target.name}')
    out.append('')
    out.append('Generated by LlamaBoss controlled Python backend (`docx_extract_text`).')
    out.append('')
    out.append('## Summary')
    out.append('')
    out.append(f'- Input file: `{target}`')
    out.append(f'- File size: {size_bytes} bytes')
    out.append('')
    out.append('## Content')
    out.append('')

    counts = render_body(body, style_names, out)
    paragraph_count = counts['paragraphs']
    table_count = counts['tables']
    heading_count = counts['headings']

    word_dir.mkdir(parents=True, exist_ok=True)
    output_name = safe_name(target.stem) + '_extracted_text.md'
    output_path = unique_path(word_dir, output_name)

    output_text = '\n'.join(out).rstrip() + '\n'
    output_path.write_text(output_text, encoding='utf-8')

    extracted_chars = len(output_text)

    emit({
        'ok': True,
        'helper': 'docx_extract_text',
        'input_path':       str(target),
        'output_path':      str(output_path),
        'output_filename':  output_path.name,
        'cwd':              str(cwd),
        'word_dir':         str(word_dir),
        'file_size_bytes':  size_bytes,
        'paragraph_count':  paragraph_count,
        'heading_count':    heading_count,
        'table_count':      table_count,
        'extracted_char_count': extracted_chars,
        'extractor':        'python-docx',
        'fallback_used':    False,
    })


if __name__ == '__main__':
    main()
