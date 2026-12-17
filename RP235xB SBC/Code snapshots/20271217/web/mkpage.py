# Turns web/index.html into httpd_page.h (the page as a C string).
#   python web/mkpage.py        (run from the project folder)
html = open('web/index.html', 'rb').read()
def esc(b):
    c = chr(b)
    if c == '\\': return '\\\\'
    if c == '"':  return '\\"'
    if c == '\n': return '\\n'
    if c == '\r': return ''
    if b < 32 or b > 126: return '\\%03o' % b
    return c
out = ['// The built-in web page, made from web/index.html by web/mkpage.py: change\n'
       '// that file and run the script; do not edit this one.\n',
       'static const char httpd_page[] =\n']
line = ''
for b in html:
    line += esc(b)
    if b == 10 or len(line) >= 100:
        out.append('    "' + line + '"\n')
        line = ''
if line:
    out.append('    "' + line + '"\n')
out.append('    ;\n')
open('httpd_page.h', 'w').write(''.join(out))
print('httpd_page.h written:', len(html), 'bytes of page')
