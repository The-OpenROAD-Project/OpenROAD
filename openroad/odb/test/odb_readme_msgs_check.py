import os
import sys
from md_roff_compat import man2_translate, man3_translate

# Test objective: Check man2/man3 items parsed.

cur_dir = os.getcwd()
doc_dir = os.path.join(
    os.path.dirname(os.path.dirname(os.path.dirname(cur_dir))), "docs"
)
save_dir = os.path.join(cur_dir, "results/docs")
os.makedirs(save_dir, exist_ok=True)

readme_path = os.path.join(cur_dir, "../README.md")
messages_path = os.path.join(cur_dir, "../messages.txt")

# dbTable.inc logs these. A .inc file missing from the messages_txt source
# list drops them from messages.txt, and so from the man3 pages.
with open(messages_path, encoding="utf-8") as f:
    message_ids = {" ".join(line.split()[:2]) for line in f}
for message_id in ("ODB 0477", "ODB 0570"):
    if message_id not in message_ids:
        sys.exit(f"{message_id} from dbTable.inc is missing from messages.txt")

man2_translate(readme_path, save_dir)
man3_translate(messages_path, save_dir)
