# README.md -> 说明.txt 简易转换：去 markdown 标记，保内容，UTF-8 BOM（记事本直开不乱码）
import re
import sys


def _strip_inline(s):
    # 先保护行内代码，避免把代码里的 **（如 **/*.wav）误当粗体剥离
    codes = []

    def stash(m):
        codes.append(m.group(1))
        return "\x00CODE%d\x00" % (len(codes) - 1)

    s = re.sub(r"`([^`]+)`", stash, s)
    s = re.sub(r"\[([^\]]+)\]\(([^)]+)\)", r"\1（\2）", s)  # 链接展开
    s = re.sub(r"\*\*([^*]+)\*\*", r"\1", s)                 # 粗体
    for i, c in enumerate(codes):
        s = s.replace("\x00CODE%d\x00" % i, c)
    return s


def convert(src, dst):
    with open(src, encoding="utf-8-sig") as f:
        text = f.read()
    out, fence = [], False
    for line in text.splitlines():
        s = line.rstrip()
        if s.strip().startswith("```"):
            fence = not fence
            continue
        if fence:
            out.append(line)  # 代码块内容原样保留
            continue
        m = re.match(r"^(#{1,6})\s+(.*)$", s)
        if m:
            lvl, t = len(m.group(1)), _strip_inline(m.group(2))
            if lvl == 1:
                out.append(t)
                out.append("=" * 40)
            else:
                out.append("")
                out.append("【" + t + "】")
            continue
        s = _strip_inline(s)
        s = re.sub(r"^(\s*)[-*]\s+", r"\1· ", s)  # 保留嵌套列表缩进
        out.append(s)
    # 折叠多余空行（标题前插的空行可能连出 2+ 空行）
    txt = re.sub(r"\n{3,}", "\n\n", "\n".join(out)).strip() + "\n"
    with open(dst, "w", encoding="utf-8-sig", newline="") as f:
        f.write(txt)
    print("wrote", dst, len(txt), "chars")


# 便携包批量：从仓库源 docs\portable 转换到便携根（路径由 __file__ 推算，避免写死盘符）
def portable_both():
    import os
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    pairs = [
        (os.path.join(root, "docs", "portable", "README_GPU.md"),
         os.path.join(root, "Portable_GPU", "说明.txt")),
        (os.path.join(root, "docs", "portable", "README_CPU.md"),
         os.path.join(root, "Portable_CPU", "说明.txt")),
    ]
    for src, dst in pairs:
        convert(src, dst)


if __name__ == "__main__":
    if len(sys.argv) == 1:
        portable_both()
    elif len(sys.argv) == 3:
        convert(sys.argv[1], sys.argv[2])
    else:
        sys.stderr.write("用法: python md2txt.py [src.md dst.txt]\n")
        sys.exit(2)
