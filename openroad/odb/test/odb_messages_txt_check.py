import os
import sys

cur_dir = os.path.dirname(os.path.abspath(__file__))
messages_path = os.path.join(cur_dir, "../messages.txt")

# dbTable.inc logs these. A .inc file missing from the messages_txt source
# list drops them from messages.txt, and so from the man3 pages.
with open(messages_path, encoding="utf-8") as f:
    message_ids = {" ".join(line.split()[:2]) for line in f}
for message_id in ("ODB 0477", "ODB 0570"):
    if message_id not in message_ids:
        sys.exit(f"{message_id} from dbTable.inc is missing from messages.txt")
