"""在 Gitee Go 中检测标签、编译固件并发布 Gitee 发行版"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from build_release import PROJECT_DIR, build_release, commit_notes, git_output

API_ROOT = "https://gitee.com/api/v5"
VERSION_TAG_PATTERN = re.compile(r"v[0-9]{2}\.[0-9]{2}\.[0-9]{2}(?:\.[0-9]{1,3})?")
FIRMWARE_PACKAGE_PATTERN = re.compile(
    r"^(?P<target>.+)-(?P<version>[0-9]{2}\.[0-9]{2}\.[0-9]{2}(?:\.[0-9]{1,3})?)"
    r"(?P<factory>\.factory)?\.bin$"
)


def version_sort_key(tag: str) -> Tuple[int, ...]:
    """把版本标签转换为可排序的数字元组"""
    match = re.fullmatch(r"v([0-9]{2})\.([0-9]{2})\.([0-9]{2})(?:\.([0-9]{1,3}))?", tag)
    if not match:
        return (-1,)
    return (
        int(match.group(1)),
        int(match.group(2)),
        int(match.group(3)),
        int(match.group(4) or 0),
    )


def tag_points_at_head(project_dir: Path) -> List[str]:
    """读取当前提交上的本地标签"""
    try:
        output = git_output(project_dir, "tag", "--points-at", "HEAD")
    except (OSError, subprocess.CalledProcessError):
        return []
    return [line.strip() for line in output.splitlines() if line.strip()]


def remote_tags_at_head(project_dir: Path) -> List[str]:
    """通过远端标签列表查找指向当前提交的标签"""
    try:
        head = git_output(project_dir, "rev-parse", "HEAD")
        output = git_output(project_dir, "ls-remote", "--tags", "origin")
    except (OSError, subprocess.CalledProcessError):
        return []
    commits: Dict[str, str] = {}
    for line in output.splitlines():
        parts = line.split()
        if len(parts) != 2 or not parts[1].startswith("refs/tags/"):
            continue
        sha, ref = parts
        name = ref[len("refs/tags/"):]
        peeled = name.endswith("^{}")
        if peeled:
            name = name[:-3]
        if peeled or name not in commits:
            commits[name] = sha
    return [name for name, sha in commits.items() if sha == head]


def detect_tag(project_dir: Path, explicit_tag: Optional[str] = None) -> Optional[str]:
    """检测当前构建对应的 v* 发布标签，普通分支返回 None"""
    if explicit_tag:
        return explicit_tag.strip()
    for env_name in ("RELEASE_TAG", "GITEE_TAG"):
        value = os.environ.get(env_name, "").strip()
        if value:
            return value.removeprefix("refs/tags/")
    branch = os.environ.get("GITEE_BRANCH", "").strip()
    if branch.startswith("refs/tags/"):
        branch = branch[len("refs/tags/"):]
    if VERSION_TAG_PATTERN.fullmatch(branch):
        return branch
    candidates = [tag for tag in tag_points_at_head(project_dir) if VERSION_TAG_PATTERN.fullmatch(tag)]
    if not candidates:
        candidates = [tag for tag in remote_tags_at_head(project_dir) if VERSION_TAG_PATTERN.fullmatch(tag)]
    if not candidates:
        return None
    return max(candidates, key=version_sort_key)


def parse_remote_slug(remote_url: str) -> Optional[Tuple[str, str, str]]:
    """解析常见 Git 远端地址中的主机名和 owner/repo"""
    value = remote_url.strip()
    if not value:
        return None
    host = ""
    path = value
    if "://" in value:
        parsed = urllib.parse.urlparse(value)
        host = (parsed.hostname or "").lower()
        path = parsed.path
    else:
        match = re.match(r"^[^@/]+@([^:]+):(.+)$", value)
        if match:
            host = match.group(1).lower()
            path = match.group(2)
    path = path.strip("/")
    if path.endswith(".git"):
        path = path[:-4]
    parts = [part for part in path.split("/") if part]
    if len(parts) < 2:
        return None
    return host, parts[-2], parts[-1]


def normalize_repo_slug(value: str) -> Optional[Tuple[str, str]]:
    """解析 owner/repo 形式的仓库标识"""
    parts = [part for part in value.strip().strip("/").split("/") if part]
    if len(parts) != 2:
        return None
    return parts[0], parts[1]


def resolve_repo(project_dir: Path, explicit_repo: Optional[str] = None) -> Tuple[str, str]:
    """确定 Gitee 仓库的 owner 和 repo"""
    if explicit_repo:
        slug = normalize_repo_slug(explicit_repo)
        if slug is None:
            raise ValueError("--repo 必须使用 owner/repo 格式")
        return slug
    env_repo = os.environ.get("GITEE_REPO", "").strip()
    env_owner = os.environ.get("GITEE_OWNER", "").strip()
    if env_repo:
        direct = normalize_repo_slug(env_repo)
        if direct is not None:
            return direct
        if env_owner and "/" not in env_repo:
            return env_owner, env_repo
    try:
        remote = git_output(project_dir, "remote", "get-url", "origin")
    except (OSError, subprocess.CalledProcessError):
        remote = ""
    parsed = parse_remote_slug(remote)
    if parsed is not None:
        host, owner, repo = parsed
        if host in ("gitee.com", "www.gitee.com") or env_repo in (repo, f"{owner}/{repo}"):
            return owner, repo
    raise RuntimeError("无法确定 Gitee 仓库，请用 --repo owner/repo 指定")


def api_request(
    method: str,
    url: str,
    data: Optional[bytes] = None,
    headers: Optional[Dict[str, str]] = None,
    timeout: int = 60,
    not_found_ok: bool = False,
) -> object:
    """调用 Gitee API 并返回 JSON，错误时隐藏访问令牌"""
    request_headers = {
        "Accept": "application/json",
        "User-Agent": "bmcu-esp-release",
    }
    if headers:
        request_headers.update(headers)
    request = urllib.request.Request(
        url,
        data=data,
        headers=request_headers,
        method=method,
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            payload = response.read()
    except urllib.error.HTTPError as exc:
        if not_found_ok and exc.code == 404:
            return None
        detail = exc.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"Gitee API {method} 失败：HTTP {exc.code} {detail[:500]}")
    except urllib.error.URLError as exc:
        raise RuntimeError(f"Gitee API {method} 失败：{exc.reason}")
    if not payload:
        return None
    text = payload.decode("utf-8")
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"Gitee API {method} 返回了非 JSON 内容：{text[:500]}") from exc


def with_access_token(url: str, token: str, **params: object) -> str:
    """在请求地址后附加访问令牌和查询参数"""
    query = urllib.parse.urlencode({"access_token": token, **params})
    separator = "&" if "?" in url else "?"
    return f"{url}{separator}{query}"


def get_release_by_tag(api: str, token: str, tag: str) -> Optional[Dict[str, object]]:
    """查询指定标签的 Gitee 发行版，不存在时返回 None"""
    encoded_tag = urllib.parse.quote(tag, safe="")
    url = with_access_token(f"{api}/releases/tags/{encoded_tag}", token)
    data = api_request("GET", url, not_found_ok=True)
    if data in (None, [], ""):
        return None
    if not isinstance(data, dict) or "id" not in data:
        raise RuntimeError(f"查询 Gitee 发行版返回异常：{str(data)[:300]}")
    return data


def create_or_update_release(
    api: str,
    token: str,
    tag: str,
    name: str,
    body: str,
    target_commitish: str,
) -> Dict[str, object]:
    """创建或更新 Gitee 发行版，重复执行不会报错"""
    release = get_release_by_tag(api, token, tag)
    if release is None:
        form = urllib.parse.urlencode(
            {
                "access_token": token,
                "tag_name": tag,
                "name": name,
                "body": body,
                "prerelease": "false",
                "target_commitish": target_commitish,
            }
        ).encode("utf-8")
        release = api_request(
            "POST",
            f"{api}/releases",
            data=form,
            headers={"Content-Type": "application/x-www-form-urlencoded"},
            timeout=60,
        )
        print(f"已创建 Gitee 发行版 {tag}")
    else:
        release_id = release["id"]
        form = urllib.parse.urlencode(
            {
                "access_token": token,
                "tag_name": tag,
                "name": name,
                "body": body,
                "prerelease": "false",
            }
        ).encode("utf-8")
        updated = api_request(
            "PATCH",
            f"{api}/releases/{release_id}",
            data=form,
            headers={"Content-Type": "application/x-www-form-urlencoded"},
            timeout=60,
        )
        if isinstance(updated, dict):
            release = updated
        print(f"已更新 Gitee 发行版 {tag}（id={release_id}）")
    if not isinstance(release, dict) or "id" not in release:
        raise RuntimeError("创建或更新 Gitee 发行版失败")
    return release


def list_attachments(api: str, token: str, release_id: object) -> List[Dict[str, object]]:
    """分页读取发行版的全部附件"""
    attachments: List[Dict[str, object]] = []
    page = 1
    while True:
        url = with_access_token(
            f"{api}/releases/{release_id}/attach_files",
            token,
            page=page,
            per_page=100,
        )
        items = api_request("GET", url)
        if not items:
            break
        if not isinstance(items, list):
            raise RuntimeError("读取 Gitee 发行版附件返回异常")
        attachments.extend(item for item in items if isinstance(item, dict))
        if len(items) < 100:
            break
        page += 1
    return attachments


def delete_attachment(api: str, token: str, release_id: object, attachment_id: object) -> None:
    """删除发行版中的指定附件"""
    url = with_access_token(
        f"{api}/releases/{release_id}/attach_files/{attachment_id}",
        token,
    )
    api_request("DELETE", url)


def encode_multipart(
    fields: Dict[str, str],
    file_field: str,
    file_path: Path,
    content_type: str,
) -> Tuple[bytes, str]:
    """构造上传发行版附件所需的 multipart/form-data 请求体"""
    boundary = f"----bmcu-esp-{uuid.uuid4().hex}"
    chunks: List[bytes] = []
    for key, value in fields.items():
        chunks.append(f"--{boundary}\r\n".encode("ascii"))
        chunks.append(f'Content-Disposition: form-data; name="{key}"\r\n\r\n'.encode("utf-8"))
        chunks.append(str(value).encode("utf-8"))
        chunks.append(b"\r\n")
    filename = file_path.name.replace('"', "_")
    chunks.append(f"--{boundary}\r\n".encode("ascii"))
    chunks.append(
        f'Content-Disposition: form-data; name="{file_field}"; filename="{filename}"\r\n'.encode("utf-8")
    )
    chunks.append(f"Content-Type: {content_type}\r\n\r\n".encode("ascii"))
    chunks.append(file_path.read_bytes())
    chunks.append(b"\r\n")
    chunks.append(f"--{boundary}--\r\n".encode("ascii"))
    return b"".join(chunks), f"multipart/form-data; boundary={boundary}"


def ordered_attachments(files: List[Path]) -> List[Path]:
    """按先固件、后清单的顺序排列附件"""
    names = {path.name for path in files}
    ordered = sorted((path for path in files if path.name != "manifest.json"), key=lambda path: path.name)
    if "manifest.json" in names:
        ordered.append(next(path for path in files if path.name == "manifest.json"))
    return ordered


def prepare_gitee_plugin_artifacts(project_dir: Path, files: List[Path]) -> List[Path]:
    """生成供 Gitee Release 插件上传的固定文件名附件，并同步清单地址"""
    output_dir = project_dir / "dist" / "gitee-release"
    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True)
    prepared: List[Path] = []
    renamed: Dict[str, str] = {}
    manifest_source: Optional[Path] = None
    for source in files:
        if source.name == "manifest.json":
            manifest_source = source
            continue
        match = FIRMWARE_PACKAGE_PATTERN.fullmatch(source.name)
        if match is None:
            raise RuntimeError(f"无法为 Gitee Release 生成固定附件名：{source.name}")
        suffix = ".factory.bin" if match.group("factory") else ".bin"
        target = output_dir / f"{match.group('target')}{suffix}"
        shutil.copyfile(source, target)
        renamed[source.name] = target.name
        prepared.append(target)
    if manifest_source is not None:
        manifest = json.loads(manifest_source.read_text(encoding="utf-8"))
        for entry in manifest.values():
            if isinstance(entry, dict) and entry.get("url") in renamed:
                entry["url"] = renamed[entry["url"]]
        target = output_dir / manifest_source.name
        target.write_text(
            json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
        prepared.append(target)
    return sorted(prepared, key=lambda path: path.name)


def replace_attachments(
    api: str,
    token: str,
    release_id: object,
    files: List[Path],
) -> None:
    """替换发行版中同名的旧附件，并上传本次构建产物"""
    existing = list_attachments(api, token, release_id)
    by_name: Dict[str, List[Dict[str, object]]] = {}
    for item in existing:
        name = item.get("name")
        if isinstance(name, str) and item.get("id") is not None:
            by_name.setdefault(name, []).append(item)
    for path in ordered_attachments(files):
        name = path.name
        for old in by_name.pop(name, []):
            delete_attachment(api, token, release_id, old["id"])
            print(f"已删除旧附件 {name}（id={old['id']}）")
        content_type = "application/json" if path.suffix == ".json" else "application/octet-stream"
        body, multipart_type = encode_multipart(
            {"access_token": token},
            "file",
            path,
            content_type,
        )
        result = api_request(
            "POST",
            f"{api}/releases/{release_id}/attach_files",
            data=body,
            headers={"Content-Type": multipart_type},
            timeout=180,
        )
        if not isinstance(result, dict) or result.get("name") != name:
            raise RuntimeError(f"上传 Gitee 发行版附件失败：{name}")
        url = result.get("browser_download_url", "")
        print(f"已上传附件 {name}（{path.stat().st_size} 字节）")
        if isinstance(url, str) and url:
            print(f"  下载地址：{url}")


def read_release_body(project_dir: Path) -> str:
    """读取发行说明并附加当前提交标题"""
    body = (project_dir / "scripts" / "release_body.md").read_text(encoding="utf-8").rstrip()
    notes = commit_notes(project_dir)
    if notes:
        body += f"\n\n---\n\n本次提交：{notes}"
    return body + "\n"


def publish_gitee_release(
    project_dir: Path,
    tag: str,
    files: List[Path],
    explicit_repo: Optional[str] = None,
    token: str = "",
) -> str:
    """创建或更新 Gitee 发行版并上传本次构建的全部附件"""
    owner, repo = resolve_repo(project_dir, explicit_repo)
    api = (
        f"{API_ROOT}/repos/{urllib.parse.quote(owner, safe='')}/"
        f"{urllib.parse.quote(repo, safe='')}"
    )
    target_commitish = git_output(project_dir, "rev-parse", "HEAD")
    release = create_or_update_release(
        api,
        token,
        tag,
        f"BMCU-ESP {tag}",
        read_release_body(project_dir),
        target_commitish,
    )
    replace_attachments(api, token, release["id"], files)
    page = f"https://gitee.com/{owner}/{repo}/releases/tag/{urllib.parse.quote(tag, safe='')}"
    print(f"Gitee 发行版页面：{page}")
    return page


def main(argv: Optional[List[str]] = None) -> int:
    """命令行入口：按分支构建，命中 v* 标签时发布 Gitee 发行版"""
    parser = argparse.ArgumentParser(description="编译并发布 BMCU-ESP Gitee 发行版")
    parser.add_argument("--tag", help="发布标签，例如 v26.12.18；默认自动检测当前提交的 v* 标签")
    parser.add_argument("--require-tag", action="store_true", help="未检测到发布标签时以错误退出")
    parser.add_argument("--repo", help="Gitee 仓库 owner/repo，默认从 origin 解析")
    parser.add_argument("--skip-build", action="store_true", help="跳过编译，直接打包现有构建产物")
    parser.add_argument("--no-publish", action="store_true", help="只编译打包，不发版")
    parser.add_argument("--plugin-artifacts", action="store_true", help="生成 Gitee Release 插件使用的固定文件名附件")
    parser.add_argument("--dry-run", action="store_true", help="只打印发布计划，不请求 Gitee API")
    args = parser.parse_args(argv)
    try:
        tag = detect_tag(PROJECT_DIR, args.tag)
        print(f"检测到发布标签：{tag}" if tag else "当前构建未检测到发布标签")
        if args.require_tag and tag is None:
            raise RuntimeError("标签发布流水线未检测到 v* 标签，请检查 Gitee Go 的 Tag Push 触发和代码引用")
        token = os.environ.get("RELEASE_TOKEN", "").strip()
        if tag is not None and not args.no_publish and not args.dry_run and not token:
            raise RuntimeError(
                "缺少 RELEASE_TOKEN，请在 Gitee Go 流水线设置 → 参数中添加保密参数 "
                "RELEASE_TOKEN（需要 projects 权限）"
            )
        version, files = build_release(PROJECT_DIR, tag=tag, skip_build=args.skip_build)
        print(f"已生成版本 {version} 的发布产物（{len(files)} 个文件）：")
        for path in ordered_attachments(files):
            print(f"  {path.name} ({path.stat().st_size} 字节)")
        if args.plugin_artifacts:
            plugin_files = prepare_gitee_plugin_artifacts(PROJECT_DIR, files)
            print(f"已生成 Gitee Release 插件附件（{len(plugin_files)} 个文件）：")
            for path in plugin_files:
                print(f"  {path.relative_to(PROJECT_DIR)} ({path.stat().st_size} 字节)")
        if args.no_publish or tag is None:
            print("本次为普通构建，不发布 Gitee 发行版")
            return 0
        owner, repo = resolve_repo(PROJECT_DIR, args.repo)
        if args.dry_run:
            print(f"[dry-run] 仓库：{owner}/{repo}")
            print(f"[dry-run] 发行版：BMCU-ESP {tag}")
            print("[dry-run] 将创建或更新发行版，并替换同名附件")
            return 0
        publish_gitee_release(PROJECT_DIR, tag, files, args.repo, token)
        return 0
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
