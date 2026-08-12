import json

with open('elementor_broken.json', 'r', encoding='utf-8') as f:
    data = json.load(f)

html_content = data[0]["elements"][0]["settings"]["html"]

# 1. Remove the entire duplicate/broken `<style>` for navbar that the previous model added
bad_style_start = html_content.find('<style>\n/* Navbar */\n.navbar {\n  background: #33508E;')
if bad_style_start != -1:
    next_style = html_content.find('<style>', bad_style_start + 1)
    if next_style != -1:
        html_content = html_content[:bad_style_start] + html_content[next_style:]

# 2. Fix the first <style> which has a missing semicolon and extra }
html_content = html_content.replace('background:#699C68 \n  padding: 10px 40px;', 'background:#699C68;\n  padding: 10px 40px;')
html_content = html_content.replace('.btn-green:hover {\n  background: #507C58;\n}\n}', '.btn-green:hover {\n  background: #507C58;\n}')

# 3. Fix the .hero CSS
old_hero_css = """.hero {
  height: 100vh;        width: 100vw !important;
        position: relative !important;
        left: 50% !important;
        transform: translateX(-50%) !important;
        margin-top: -40px !important; /* <--- ตัวนี้จะดึงรูปขึ้นไปทับขอบบน */"""

new_hero_css = """.hero {
  min-height: 80vh;
  width: 100vw !important;
  margin-left: calc(-50vw + 50%);"""

html_content = html_content.replace(old_hero_css, new_hero_css)

data[0]["elements"][0]["settings"]["html"] = html_content

with open('elementor_fixed.json', 'w', encoding='utf-8') as f:
    json.dump(data, f, ensure_ascii=False, separators=(',', ':'))

