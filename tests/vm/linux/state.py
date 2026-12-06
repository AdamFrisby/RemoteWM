import sys, json
keys = sys.argv[1:] or ["desktopWindows"]
for l in sys.stdin:
    if l.startswith("STATE"):
        o = json.loads(l[l.index("{"):])
        for k in keys:
            v = o.get(k)
            if isinstance(v, list):
                print(k + ":"); [print("  ", json.dumps(x)) for x in v]
            else:
                print(k + ":", json.dumps(v))
