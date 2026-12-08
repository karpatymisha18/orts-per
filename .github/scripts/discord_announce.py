# The Discord message of a release (discord-announce.sh runs it): one embed
# in the manner of a release card. The version's CHANGELOG section gives the
# title and the opening paragraph; its "### Коротко" subsection ("В игре",
# "Технически") the list of what is new, as written; without it, the items'
# heads of each subsection. Below: the version, the date, the archive.
#   discord_announce.py <tag> <release url> <download url> <unix time>
#                       [--test] [--unreleased]
import json
import re
import sys

sys.stdout.reconfigure(encoding='utf-8')
tag, url, download, when = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
test = '--test' in sys.argv[5:]
unreleased = '--unreleased' in sys.argv[5:]
logo = 'https://raw.githubusercontent.com/SmileDoge/openRTS/master/resources/logo.png'

lines = open('CHANGELOG.md', encoding='utf-8').read().split('\n')
subtitle, intro, sections, brief = '', [], [], None
start = next((i for i, l in enumerate(lines) if l.startswith('## ' + tag + ' ') or l.strip() == '## ' + tag), None)
if start is not None:
    subtitle = lines[start][3:].strip()[len(tag):].strip().lstrip('—-').strip()
    # "в работе" marks a version not released yet, it is no title.
    if subtitle.lower() == 'в работе':
        subtitle = ''
    i = start + 1
    while i < len(lines) and not lines[i].strip():
        i += 1
    while i < len(lines) and lines[i].strip() and not lines[i].startswith('#'):
        intro.append(lines[i].strip())
        i += 1
    item, short = None, None
    for line in lines[start + 1:]:
        if line.startswith('## '):
            break
        if line.startswith('### '):
            name = line[4:].strip()
            short = [] if name.lower() == 'коротко' else None
            if short is not None:
                brief = short
                continue
            sections.append((name, []))
            item = None
        elif short is not None:
            short.append(line)
        elif line.startswith('- ') and sections:
            item = [line[2:].strip()]
            sections[-1][1].append(item)
        elif line.startswith('  ') and item is not None and line.strip():
            item.append(line.strip())
        elif not line.strip():
            item = None


def marks_of(text):
    # The marks that end a part of an item, outside quotes («...», "...")
    # and code (`...`).
    marks, depth, straight, code = [], 0, False, False
    for k, c in enumerate(text):
        if c == '`':
            code = not code
        elif code:
            continue
        elif c == '«':
            depth += 1
        elif c == '»':
            depth = max(depth - 1, 0)
        elif c == '"':
            straight = not straight
        elif depth == 0 and not straight and c in ':.;' and text[k + 1:k + 2] == ' ':
            marks.append((k, c))
    return marks


def labelled(text):
    # "3ЭС4К: заработал МСУД" -> "**3ЭС4К**: заработал МСУД" (a short label).
    marks = marks_of(text)
    if marks and marks[0][1] == ':' and marks[0][0] <= 40:
        k = marks[0][0]
        return '**' + text[:k] + '**' + text[k:]
    return text


def head(text):
    text = ' '.join(text.split())
    # Asides in brackets left out, they do not end the head.
    while True:
        shorter = re.sub(r' ?\([^()]*\)', '', text)
        if shorter == text:
            break
        text = shorter
    marks = marks_of(text)
    # A short label before a colon keeps what follows it, up to the next mark.
    cut = marks[0][0] if marks else len(text)
    if marks and marks[0][1] == ':' and cut <= 40:
        cut = marks[1][0] if len(marks) > 1 else len(text)
    text = text[:cut].rstrip('.:,;')
    if len(text) > 140:
        text = text[:140].rsplit(' ', 1)[0] + '…'
    return text


# The marks of the "Коротко" headings and of the subsections.
icons = {'в игре': '🚆', 'технически': '🔧'}


def heading_of(name):
    mark = icons.get(name.strip('*: ').lower())
    return (mark + ' ' if mark else '') + '**' + name.strip('*: ') + '**'


def brief_text(raw):
    out = []
    for line in raw:
        if line.startswith('- '):
            out.append('• ' + labelled(line[2:].strip()))
        elif line.startswith('  ') and line.strip() and out and out[-1].startswith('• '):
            out[-1] += ' ' + line.strip()
        elif re.fullmatch(r'\*\*[^*]+\*\*:?', line.strip()):
            if out and out[-1]:
                out.append('')
            out.append(heading_of(line.strip()))
        elif line.strip():
            out.append(line.strip())
        elif out and out[-1]:
            out.append('')
    return '\n'.join(out).strip()


news = brief_text(brief) if brief is not None else ''
if not news:
    news = '\n\n'.join(heading_of(name) + ''.join('\n• ' + labelled(head(' '.join(it))) for it in items)
                       for name, items in sections)

description = '*Пробное сообщение: так будет выглядеть анонс выпуска.*\n\n' if test else ''
if intro:
    description += '> ' + ' '.join(intro) + '\n\n'
description += news
tail = '\n\n[Полный список изменений →](' + url + ')'
if len(description) + len(tail) > 4000:
    description = description[:4000 - len(tail) - 2].rsplit('\n', 1)[0] + '\n…'
description += tail

fields = [
    {'name': 'Версия', 'value': '`' + tag + '`', 'inline': True},
    {'name': 'Вышла', 'value': '<t:%d:D>\n<t:%d:R>' % (when, when), 'inline': True},
    {'name': 'Скачать', 'value': 'после выпуска' if unreleased else '[архив для Windows](' + download + ')', 'inline': True},
]
title = ('Проба · ' if test else '') + 'openRTS ' + tag + (' — ' + subtitle if subtitle else '')
embed = {
    'title': title[:256],
    'url': url,
    'description': description,
    'fields': fields,
    'footer': {'text': 'Нужны своя сборка RTS и Visual C++ (x64)'},
    'color': 0x3F86D8,  # the blue of the openRTS logo
}
print(json.dumps({'username': 'openRTS', 'avatar_url': logo, 'embeds': [embed]}, ensure_ascii=False))
