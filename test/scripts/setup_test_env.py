#!/usr/bin/env python3
"""
测试环境初始化 — 拷贝证书/SQL/DKIM，生成 mock 和 real 两套配置。

生成文件:
  test/config/
    ├── crt/                    # 从 config/crt/ 拷贝
    ├── dkim/                   # 从 config/dkim/ 拷贝
    ├── create_tables.sql       # 从 config/sql/ 拷贝
    ├── db_config.json          # 数据库配置
    ├── router_config.json      # 分片配置
    ├── smtps_mock.json         # mock 模式: use_database=false
    ├── imaps_mock.json         # mock 模式: use_database=false
    ├── smtps_real.json         # real 模式: use_database=true
    └── imaps_real.json         # real 模式: use_database=true
  上述协议配置各自引用同名的 .resources.json。

运行时目录（默认 /tmp/protorelay_test/，重启自动清除）:
    ├── mail/                   # 邮件落盘
    ├── attachments/            # 附件落盘
    └── logs/                   # 日志

用法:
  python3 test/scripts/setup_test_env.py          # 生成所有
  python3 test/scripts/setup_test_env.py --clean  # 清理

环境变量（多 agent worktree 并行时由 tools/agents/new-worktree.sh 设置，单人使用无需理会）:
  PROTORELAY_TEST_TMP_ROOT   运行时目录根（默认 /tmp/protorelay_test）
  PROTORELAY_TEST_PORT_BASE  监听端口基准：SMTP tcp/ssl/submission = base+0/+1/+2，
                             IMAP tcp/ssl = base+3/+4（默认 2525/8465/8587 与 1414/8993）
"""
import os
import shutil
import sys
import argparse
from pathlib import Path

PROJECT_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TEST_DIR    = os.path.join(PROJECT_DIR, "test")
sys.path.insert(0, TEST_DIR)
from mail_config_fixture import read_server_config, write_server_config
CONFIG_DIR  = os.path.join(TEST_DIR, "config")
DEFAULT_TMP_ROOT = "/tmp/protorelay_test"
TMP_ROOT    = os.environ.get("PROTORELAY_TEST_TMP_ROOT") or DEFAULT_TMP_ROOT

# ── 端口（高端口避免 sudo；PROTORELAY_TEST_PORT_BASE 可整体平移到独占端口段）────
def _ports():
    base = os.environ.get("PROTORELAY_TEST_PORT_BASE")
    if base:
        b = int(base)
        smtp = [b, b + 1, b + 2]
        imap = [b + 3, b + 4]
    else:
        smtp = [2525, 8465, 8587]
        imap = [1414, 8993]
    smtp_ports = [
        {"type": "tcp", "port": smtp[0], "auth_policy": "off"},
        {"type": "ssl", "port": smtp[1], "auth_policy": "on"},
        {"type": "tcp", "port": smtp[2], "auth_policy": "on"},
    ]
    imap_ports = [
        {"type": "tcp", "port": imap[0]},
        {"type": "ssl", "port": imap[1]},
    ]
    return smtp_ports, imap_ports

SMTP_PORTS, IMAP_PORTS = _ports()

# ── 测试账号（硬编码，不会删）────
TEST_USER     = "test2@test.local"
TEST_PASSWORD = "test123"


def copy_dir(src, dst):
    """拷贝目录（覆盖已有）。"""
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    if os.path.isdir(src):
        shutil.copytree(src, dst)
        return True
    return False


def copy_file(src, dst):
    """拷贝文件。"""
    if os.path.exists(src):
        shutil.copy2(src, dst)
        return True
    return False


FIXTURES = tuple(f"{name}_{mode}.json" for name in ("smtps", "imaps") for mode in ("mock", "real"))


def gen_config(name, mode):
    """Generate a private protocol/resource pair from the tracked test examples."""
    cfg, resources = read_server_config(Path(CONFIG_DIR) / f"{name}_test.example.json")
    cfg["listeners"] = SMTP_PORTS if name == "smtps" else IMAP_PORTS
    cfg["transport"].update(log_to_console=True, log_to_file=False, log_file=f"{TMP_ROOT}/logs/server.log")
    resources["storage"]["local"].update(mail_path=f"{TMP_ROOT}/mail", attachment_path=f"{TMP_ROOT}/attachments")
    resources["use_database"] = mode == "real"
    if mode == "real":
        resources["db_config_file"] = "db_config.json"
    dst = Path(CONFIG_DIR) / f"{name}_{mode}.json"
    write_server_config(dst, cfg, resources)
    print(f"  [OK] {dst.name}")


def setup(mock_only=False):
    os.makedirs(CONFIG_DIR, exist_ok=True)

    # 1. 创建 /tmp 运行时目录
    for sub in ["mail", "attachments", "logs"]:
        os.makedirs(f"{TMP_ROOT}/{sub}", exist_ok=True)

    # 2. 拷贝资源
    print("[COPY]")
    # sql/ → sql/ （db_config.json 期望的 initialize_script 路径）
    # sql/ → sql_init/ （旧路径，保留兼容）
    for src_sub, dst_sub in [("crt", "crt"), ("dkim", "dkim"),
                              ("sql", "sql"), ("sql", "sql_init")]:
        src = os.path.join(PROJECT_DIR, "config", src_sub)
        dst = os.path.join(CONFIG_DIR, dst_sub)
        if copy_dir(src, dst):
            print(f"  config/{src_sub}/ → test/config/{dst_sub}/")

    # SQL 文件
    sql_src = os.path.join(PROJECT_DIR, "config", "sql", "create_tables.sql")
    sql_dst = os.path.join(CONFIG_DIR, "create_tables.sql")
    if copy_file(sql_src, sql_dst):
        print(f"  config/sql/create_tables.sql → test/config/")

    # DB / router 配置
    for name in ([] if mock_only else ["db_config.json", "router_config.json"]):
        if copy_file(os.path.join(PROJECT_DIR, "config", name),
                     os.path.join(CONFIG_DIR, name)):
            print(f"  config/{name} → test/config/")

    # 3. 生成配置
    print("\n[GEN] v2 mock / real 配置")
    for name in ("smtps", "imaps"):
        for mode in (("mock",) if mock_only else ("mock", "real")):
            gen_config(name, mode)

    # 4. 清理脚本
    # 内容不依赖生成时的机器路径/环境：目录由脚本自身位置推导，TMP_ROOT 运行时读环境变量，
    # 这样被跟踪的 cleanup_test_env.sh 在任何检出、任何 worktree 里重新生成都是同一份。
    cleanup_sh = os.path.join(TEST_DIR, "scripts", "cleanup_test_env.sh")
    with open(cleanup_sh, "w") as f:
        f.write(f'''#!/bin/bash
# 清理测试环境（由 test/scripts/setup_test_env.py 生成，请勿手改）
set -e
SCRIPT_DIR="$(cd "$(dirname "${{BASH_SOURCE[0]}}")" && pwd)"
CONFIG_DIR="${{SCRIPT_DIR}}/../config"
TMP_ROOT="${{PROTORELAY_TEST_TMP_ROOT:-{DEFAULT_TMP_ROOT}}}"
rm -rf "${{TMP_ROOT}}"
rm -rf "${{CONFIG_DIR}}/crt" "${{CONFIG_DIR}}/dkim" "${{CONFIG_DIR}}/sql_init" "${{CONFIG_DIR}}/sql"
rm -f "${{CONFIG_DIR}}/create_tables.sql"
rm -f "${{CONFIG_DIR}}/smtps_mock.json" "${{CONFIG_DIR}}/smtps_real.json"
rm -f "${{CONFIG_DIR}}/imaps_mock.json" "${{CONFIG_DIR}}/imaps_real.json"
rm -f "${{CONFIG_DIR}}/"{{smtps,imaps}}_{{mock,real}}.resources.json
rm -f "${{CONFIG_DIR}}/db_config.json" "${{CONFIG_DIR}}/router_config.json"
pkill -f "smtpsServer.*test/config" 2>/dev/null || true
pkill -f "imapsServer.*test/config" 2>/dev/null || true
echo "Test environment cleaned."
''')
    os.chmod(cleanup_sh, 0o755)
    print(f"\n[OK] test/scripts/cleanup_test_env.sh")

    # 5. 摘要
    print(f"""
=== 测试环境就绪 ===
  配置目录: {CONFIG_DIR}
  Mock 模式: smtps_mock.json / imaps_mock.json (无 DB)
  Real 模式: smtps_real.json / imaps_real.json (真实 DB)
  运行时目录: {TMP_ROOT} (重启自动清除)
  监听端口: SMTP {[p["port"] for p in SMTP_PORTS]}  IMAP {[p["port"] for p in IMAP_PORTS]}
  测试账号: {TEST_USER} / {TEST_PASSWORD}

启动 Mock:
  ./build/smtpsServer -c test/config/smtps_mock.json
启动 Real:
  ./build/smtpsServer -c test/config/smtps_real.json
""")


def clean():
    """清理测试环境。"""
    import subprocess
    subprocess.run(["pkill", "-f", "smtpsServer.*test/config"], capture_output=True)
    subprocess.run(["pkill", "-f", "imapsServer.*test/config"], capture_output=True)
    for d in [f"{TMP_ROOT}", f"{CONFIG_DIR}/crt", f"{CONFIG_DIR}/dkim",
              f"{CONFIG_DIR}/sql_init"]:
        if os.path.exists(d):
            shutil.rmtree(d, ignore_errors=True)
    for f in ("create_tables.sql", "db_config.json", "router_config.json", *FIXTURES,
              *(f.replace(".json", ".resources.json") for f in FIXTURES)):
        path = os.path.join(CONFIG_DIR, f)
        if os.path.exists(path):
            os.remove(path)
    print("Test environment cleaned.")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description="ProtoRelay 测试环境初始化")
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--clean", action="store_true", help="清理测试环境")
    mode.add_argument("--mock-only", action="store_true", help="只生成 mock 配置，不拷贝 DB 配置")
    args = p.parse_args()

    if args.clean:
        clean()
    else:
        setup(mock_only=args.mock_only)
