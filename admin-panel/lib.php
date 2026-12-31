<?php
declare(strict_types=1);

// 管理后台数据层：直接读写 update-server 下的数据文件（聊天室、应用市场）。
// 只在 index.php 中引入；直接访问本文件返回 404。

if (!defined('ADMIN_PANEL')) {
    http_response_code(404);
    exit;
}

function admin_update_dir(): string
{
    return dirname(__DIR__) . '/update-server';
}

require_once admin_update_dir() . '/market-lib.php';
require_once admin_update_dir() . '/accounts.php';
require_once admin_update_dir() . '/notice-lib.php';

const ADMIN_CHAT_ONLINE_TTL = 75;        // 与 chat.php 的 CHAT_ONLINE_TTL 保持一致
const ADMIN_CHAT_FILE_TTL = 1209600;     // 与 chat.php 的 CHAT_FILE_TTL 保持一致（14 天）

// ---------------------------------------------------------------- 通用

function admin_chat_dir(): string
{
    return admin_update_dir() . '/chat';
}

function admin_password_path(): string
{
    return admin_update_dir() . '/admin-password.php';
}

/** 管理员口令：UPDATE_ADMIN_PASSWORD 环境变量优先，其次 update-server/admin-password.php。 */
function admin_password(): string
{
    $env = getenv('UPDATE_ADMIN_PASSWORD');
    if (is_string($env) && trim($env) !== '') return trim($env);
    $path = admin_password_path();
    if (!is_file($path)) return '';
    try {
        $value = include $path;
    } catch (Throwable $e) {
        return '';
    }
    return is_string($value) ? trim($value) : '';
}

function admin_password_from_env(): bool
{
    $env = getenv('UPDATE_ADMIN_PASSWORD');
    return is_string($env) && trim($env) !== '';
}

/** 修改管理口令（写入 update-server/admin-password.php，沿用原格式）。 */
function admin_change_password(string $old, string $new): array
{
    if (admin_password_from_env()) return [false, '口令由环境变量 UPDATE_ADMIN_PASSWORD 提供，不能在这里修改。'];
    if (!hash_equals(admin_password(), $old)) return [false, '当前口令不正确。'];
    $len = strlen($new);
    if ($len < 8) return [false, '新口令至少 8 位。'];
    if ($len > 128) return [false, '新口令太长。'];
    $path = admin_password_path();
    if (!is_writable($path) && !is_writable(dirname($path))) return [false, 'admin-password.php 不可写，请检查权限。'];
    $tmp = $path . '.tmp.' . bin2hex(random_bytes(4));
    $content = '<?php return ' . var_export($new, true) . ";\n";
    if (@file_put_contents($tmp, $content, LOCK_EX) === false) return [false, '写入临时文件失败。'];
    @chmod($tmp, 0640);
    if (!@rename($tmp, $path)) {
        @unlink($tmp);
        return [false, '替换 admin-password.php 失败。'];
    }
    return [true, '管理口令已更新，下次登录生效。'];
}

function admin_jsonl_header(): string
{
    return "<?php http_response_code(404); exit; ?>\n";
}

/** 读取带首行 exit 头的 JSONL 文件。 */
function admin_read_jsonl(string $path): array
{
    $rows = [];
    if (!is_file($path)) return $rows;
    $raw = @file_get_contents($path);
    if (!is_string($raw) || $raw === '') return $rows;
    foreach (explode("\n", $raw) as $i => $line) {
        if ($i === 0) continue;
        $line = trim($line);
        if ($line === '') continue;
        $row = json_decode($line, true);
        if (is_array($row)) $rows[] = $row;
    }
    return $rows;
}

/** 加锁整文件重写 JSONL（带首行 exit 头）。 */
function admin_write_jsonl(string $path, array $rows): bool
{
    $handle = @fopen($path, 'c+b');
    if ($handle === false) return false;
    if (!flock($handle, LOCK_EX)) { fclose($handle); return false; }
    $out = admin_jsonl_header();
    foreach ($rows as $row) {
        $out .= json_encode($row, JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES) . "\n";
    }
    rewind($handle);
    ftruncate($handle, 0);
    $written = fwrite($handle, $out);
    fflush($handle);
    flock($handle, LOCK_UN);
    fclose($handle);
    return $written === strlen($out);
}

/** 只接受市场 id 允许的字符，避免拼路径时被注入。 */
function admin_valid_id(string $id): bool
{
    return (bool)preg_match('/^[a-z0-9\-]{1,32}$/', $id);
}

/** 把相对 market/ 的路径规范化并确认仍在 market/ 之内；不合法返回空串。 */
function admin_market_rel(string $rel): string
{
    $rel = ltrim(str_replace('\\', '/', trim($rel)), '/');
    if ($rel === '' || strpos($rel, '..') !== false) return '';
    return $rel;
}

// ---------------------------------------------------------------- 应用市场

function admin_market_apps(): array
{
    $apps = [];
    $jsonPath = market_dir() . '/market.json';
    if (is_file($jsonPath)) {
        $decoded = json_decode((string)@file_get_contents($jsonPath), true);
        if (is_array($decoded)) {
            foreach ($decoded as $item) {
                if (!is_array($item)) continue;
                $entry = market_public_entry($item);
                if ($entry !== null) { $entry['official'] = true; $apps[] = $entry; }
            }
        }
    }
    return $apps;
}

function admin_market_submissions(): array
{
    $rows = market_read_submissions();
    foreach ($rows as &$row) {
        $row['_pendingUpdate'] = (isset($row['pendingUpdate']) && is_array($row['pendingUpdate'])) ? $row['pendingUpdate'] : null;
    }
    unset($row);
    return $rows;
}

/** 移动待审 zip 到 market/files/<id>.zip；成功后旧包被替换。 */
function admin_install_zip(string $source, string $id): bool
{
    $target = market_dir() . '/files/' . $id . '.zip';
    if (!@rename($source, $target)) {
        if (!@copy($source, $target) || !@unlink($source)) return false;
    }
    @chmod($target, 0644);
    return true;
}

/** 通过审核：有 pendingUpdate 时提升更新，否则把待审上传改为已上架。 */
function admin_market_approve(string $id): array
{
    if (!admin_valid_id($id)) return [false, '记录 id 不合法。'];
    market_ensure_dirs();
    $handle = @fopen(market_sub_path(), 'c+b');
    if ($handle === false) return [false, '无法打开提交记录文件。'];
    flock($handle, LOCK_EX);
    $rows = market_rows_from_raw((string)stream_get_contents($handle));
    $index = null;
    foreach ($rows as $i => $row) {
        if ((string)($row['id'] ?? '') === $id) { $index = $i; break; }
    }
    if ($index === null) {
        flock($handle, LOCK_UN); fclose($handle);
        return [false, '找不到记录 ' . $id];
    }
    $row = $rows[$index];
    $pendingUpdate = !empty($row['pendingUpdate']) && is_array($row['pendingUpdate']) ? $row['pendingUpdate'] : null;

    if ($pendingUpdate !== null) {
        if ((string)($row['status'] ?? '') !== 'approved') {
            flock($handle, LOCK_UN); fclose($handle);
            return [false, '记录当前状态不是已上架，无法应用更新。'];
        }
        if (!empty($pendingUpdate['hasFile'])) {
            $rel = admin_market_rel((string)($pendingUpdate['file'] ?? ''));
            if ($rel === '') { flock($handle, LOCK_UN); fclose($handle); return [false, '更新里的文件路径不合法。']; }
            $source = market_dir() . '/' . $rel;
            if (!is_file($source)) { flock($handle, LOCK_UN); fclose($handle); return [false, '待审更新文件不存在：' . $rel]; }
            if (!admin_install_zip($source, $id)) { flock($handle, LOCK_UN); fclose($handle); return [false, '移动更新文件失败，请检查 market 目录权限。']; }
            $rows[$index]['file'] = 'files/' . $id . '.zip';
        }
        foreach (['name', 'version', 'summary', 'desc', 'exe', 'sha256', 'size'] as $key) {
            if (array_key_exists($key, $pendingUpdate)) $rows[$index][$key] = $pendingUpdate[$key];
        }
        unset($rows[$index]['pendingUpdate']);
        $rows[$index]['updateNote'] = '';
        $rows[$index]['updateVersion'] = '';
        $rows[$index]['updated'] = time();
        market_write_submissions_locked($handle, $rows);
        flock($handle, LOCK_UN); fclose($handle);
        return [true, '已通过更新：' . (string)($rows[$index]['name'] ?? '') . ' v' . (string)($rows[$index]['version'] ?? '')];
    }

    if ((string)($row['status'] ?? '') !== 'pending') {
        flock($handle, LOCK_UN); fclose($handle);
        return [false, '这条记录不是待审状态。'];
    }
    $rel = admin_market_rel((string)($row['file'] ?? ''));
    if ($rel === '') { flock($handle, LOCK_UN); fclose($handle); return [false, '记录里的文件路径不合法。']; }
    $source = market_dir() . '/' . $rel;
    if (!is_file($source)) { flock($handle, LOCK_UN); fclose($handle); return [false, '待审文件不存在：' . $rel]; }
    if (!admin_install_zip($source, $id)) { flock($handle, LOCK_UN); fclose($handle); return [false, '移动文件失败，请检查 market 目录权限。']; }
    $rows[$index]['status'] = 'approved';
    $rows[$index]['note'] = '';
    $rows[$index]['file'] = 'files/' . $id . '.zip';
    $rows[$index]['updated'] = time();
    $rows[$index]['updateNote'] = '';
    $rows[$index]['updateVersion'] = '';
    market_write_submissions_locked($handle, $rows);
    flock($handle, LOCK_UN); fclose($handle);
    return [true, '已通过并上架：' . (string)($rows[$index]['name'] ?? '')];
}

/** 驳回：有 pendingUpdate 时驳回更新（保留旧版本在线），否则驳回首次上传。 */
function admin_market_reject(string $id, string $note): array
{
    if (!admin_valid_id($id)) return [false, '记录 id 不合法。'];
    $note = trim($note);
    if (mb_strlen($note, 'UTF-8') > 200) $note = mb_substr($note, 0, 200, 'UTF-8');
    market_ensure_dirs();
    $handle = @fopen(market_sub_path(), 'c+b');
    if ($handle === false) return [false, '无法打开提交记录文件。'];
    flock($handle, LOCK_EX);
    $rows = market_rows_from_raw((string)stream_get_contents($handle));
    $index = null;
    foreach ($rows as $i => $row) {
        if ((string)($row['id'] ?? '') === $id) { $index = $i; break; }
    }
    if ($index === null) {
        flock($handle, LOCK_UN); fclose($handle);
        return [false, '找不到记录 ' . $id];
    }
    $row = $rows[$index];
    $pendingUpdate = !empty($row['pendingUpdate']) && is_array($row['pendingUpdate']) ? $row['pendingUpdate'] : null;

    if ($pendingUpdate !== null) {
        if (!empty($pendingUpdate['hasFile'])) {
            $rel = admin_market_rel((string)($pendingUpdate['file'] ?? ''));
            if ($rel !== '') {
                $source = market_dir() . '/' . $rel;
                if (is_file($source)) @unlink($source);
            }
        }
        unset($rows[$index]['pendingUpdate']);
        $rows[$index]['updateNote'] = $note;
        $rows[$index]['updateVersion'] = (string)($pendingUpdate['version'] ?? '');
        $rows[$index]['updated'] = time();
        market_write_submissions_locked($handle, $rows);
        flock($handle, LOCK_UN); fclose($handle);
        return [true, '已驳回更新：' . (string)($row['name'] ?? '') . ($note !== '' ? ' —— ' . $note : '')];
    }

    $rel = admin_market_rel((string)($row['file'] ?? ''));
    if ($rel !== '') {
        $source = market_dir() . '/' . $rel;
        if (is_file($source)) @unlink($source);
    }
    $rows[$index]['status'] = 'rejected';
    $rows[$index]['note'] = $note;
    $rows[$index]['file'] = '';
    $rows[$index]['updated'] = time();
    market_write_submissions_locked($handle, $rows);
    flock($handle, LOCK_UN); fclose($handle);
    return [true, '已驳回：' . (string)($row['name'] ?? '') . ($note !== '' ? ' —— ' . $note : '')];
}

/** 彻底删除一条上传记录（含待审/已上架 zip 与其评分）。 */
function admin_market_delete(string $id): array
{
    if (!admin_valid_id($id)) return [false, '记录 id 不合法。'];
    market_ensure_dirs();
    $handle = @fopen(market_sub_path(), 'c+b');
    if ($handle === false) return [false, '无法打开提交记录文件。'];
    flock($handle, LOCK_EX);
    $rows = market_rows_from_raw((string)stream_get_contents($handle));
    $index = null;
    foreach ($rows as $i => $row) {
        if ((string)($row['id'] ?? '') === $id) { $index = $i; break; }
    }
    if ($index === null) {
        flock($handle, LOCK_UN); fclose($handle);
        return [false, '找不到记录 ' . $id];
    }
    $row = $rows[$index];
    $pendingUpdate = !empty($row['pendingUpdate']) && is_array($row['pendingUpdate']) ? $row['pendingUpdate'] : null;
    if ($pendingUpdate !== null && !empty($pendingUpdate['hasFile'])) {
        $rel = admin_market_rel((string)($pendingUpdate['file'] ?? ''));
        if ($rel !== '' && is_file(market_dir() . '/' . $rel)) @unlink(market_dir() . '/' . $rel);
    }
    $rel = admin_market_rel((string)($row['file'] ?? ''));
    if ($rel !== '' && is_file(market_dir() . '/' . $rel)) @unlink(market_dir() . '/' . $rel);
    $appFile = market_dir() . '/files/' . $id . '.zip';
    if (is_file($appFile)) @unlink($appFile);
    array_splice($rows, $index, 1);
    market_write_submissions_locked($handle, $rows);
    flock($handle, LOCK_UN); fclose($handle);

    // 连带清掉这个应用的评分。
    $reviews = market_read_reviews();
    $kept = [];
    foreach ($reviews as $review) {
        if ((string)($review['appId'] ?? '') !== $id) $kept[] = $review;
    }
    if (count($kept) !== count($reviews)) admin_write_jsonl(market_reviews_path(), $kept);
    return [true, '已删除应用记录 ' . $id . ' 及其评分。'];
}

// ---------------------------------------------------------------- 应用内公告

/** 全部公告（含隐藏），置顶优先、发布时间倒序。 */
function admin_notices(): array
{
    return notice_sort(notice_read_all());
}

function admin_notice_find(string $id): ?array
{
    $rows = notice_read_all();
    $index = notice_find_index($rows, $id);
    return $index === null ? null : $rows[$index];
}

function admin_notice_create(string $title, string $body, bool $pinned, bool $visible): array
{
    return notice_create($title, $body, $pinned, $visible);
}

function admin_notice_update(string $id, string $title, string $body, bool $pinned, bool $visible): array
{
    return notice_update($id, $title, $body, $pinned, $visible);
}

function admin_notice_set_flag(string $id, string $field, bool $value): array
{
    return notice_set_flag($id, $field, $value);
}

function admin_notice_delete(string $id): array
{
    return notice_delete($id);
}

// ---------------------------------------------------------------- 聊天室

function admin_chat_users(): array
{
    return admin_read_jsonl(admin_chat_dir() . '/users.php');
}

function admin_chat_online_names(): array
{
    $raw = @file_get_contents(admin_chat_dir() . '/online.php');
    if (!is_string($raw) || $raw === '') return [];
    $lines = explode("\n", $raw);
    $map = [];
    foreach ($lines as $i => $line) {
        if ($i === 0) continue;
        $line = trim($line);
        if ($line === '') continue;
        $decoded = json_decode($line, true);
        if (is_array($decoded)) { $map = $decoded; break; }
    }
    $now = time();
    $names = [];
    foreach ($map as $entry) {
        if (!is_array($entry)) continue;
        if ($now - (int)($entry['t'] ?? 0) > ADMIN_CHAT_ONLINE_TTL) continue;
        $name = (string)($entry['name'] ?? '');
        if ($name !== '') $names[chat_name_key($name)] = true;
    }
    return $names;
}

function admin_chat_delete_user(string $name): array
{
    $key = chat_name_key($name);
    if ($key === '') return [false, '昵称不合法。'];
    $path = admin_chat_dir() . '/users.php';
    $users = admin_read_jsonl($path);
    $kept = [];
    $found = false;
    foreach ($users as $user) {
        if ((string)($user['key'] ?? '') === $key) { $found = true; continue; }
        $kept[] = $user;
    }
    if (!$found) return [false, '找不到账号 ' . $name];
    if (!admin_write_jsonl($path, $kept)) return [false, '写入账号文件失败。'];
    // 顺手从在线表里摘掉。
    $onlineRaw = @file_get_contents(admin_chat_dir() . '/online.php');
    if (is_string($onlineRaw) && $onlineRaw !== '') {
        $lines = explode("\n", $onlineRaw);
        $map = [];
        foreach ($lines as $i => $line) {
            if ($i === 0) continue;
            $line = trim($line);
            if ($line === '') continue;
            $decoded = json_decode($line, true);
            if (is_array($decoded)) { $map = $decoded; break; }
        }
        if (isset($map[$key])) {
            unset($map[$key]);
            $out = admin_jsonl_header() . json_encode($map, JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES) . "\n";
            @file_put_contents(admin_chat_dir() . '/online.php', $out, LOCK_EX);
        }
    }
    return [true, '已删除账号 ' . $name . '（其已上架的应用不会被删除）。'];
}

function admin_chat_messages(): array
{
    return admin_read_jsonl(admin_chat_dir() . '/messages.php');
}

function admin_chat_delete_message(int $id): array
{
    $path = admin_chat_dir() . '/messages.php';
    $rows = admin_read_jsonl($path);
    $kept = [];
    $found = false;
    foreach ($rows as $row) {
        if ((int)($row['id'] ?? 0) === $id) { $found = true; continue; }
        $kept[] = $row;
    }
    if (!$found) return [false, '找不到消息 #' . $id];
    if (!admin_write_jsonl($path, $kept)) return [false, '写入消息文件失败。'];
    return [true, '已删除消息 #' . $id . '。'];
}

function admin_chat_clear_messages(): array
{
    if (!admin_write_jsonl(admin_chat_dir() . '/messages.php', [])) return [false, '写入消息文件失败。'];
    return [true, '已清空全部聊天消息（文件本体仍按 14 天规则保留）。'];
}

/** 聊天文件索引：md5 => 记录（不做过期过滤，方便后台看到过期残留）。 */
function admin_chat_files(): array
{
    $rows = [];
    foreach (admin_read_jsonl(admin_chat_dir() . '/files.php') as $row) {
        $md5 = (string)($row['md5'] ?? '');
        if (!preg_match('/^[0-9a-f]{32}$/', $md5)) continue;
        $path = admin_chat_dir() . '/files/' . $md5;
        $row['_exists'] = is_file($path);
        $row['_diskSize'] = $row['_exists'] ? (int)@filesize($path) : 0;
        $rows[$md5] = $row;
    }
    return $rows;
}

function admin_chat_delete_file(string $md5): array
{
    if (!preg_match('/^[0-9a-f]{32}$/', $md5)) return [false, '文件标识不合法。'];
    $path = admin_chat_dir() . '/files/' . $md5;
    if (is_file($path)) @unlink($path);
    $index = admin_chat_dir() . '/files.php';
    $rows = [];
    foreach (admin_read_jsonl($index) as $row) {
        if ((string)($row['md5'] ?? '') === $md5) continue;
        $rows[] = $row;
    }
    if (!admin_write_jsonl($index, $rows)) return [false, '写入文件索引失败。'];
    return [true, '已删除聊天文件 ' . $md5 . '（引用它的消息会显示已过期）。'];
}

// ---------------------------------------------------------------- 评分

function admin_reviews(): array
{
    return admin_read_jsonl(market_reviews_path());
}

function admin_delete_review(string $appId, string $ownerKey): array
{
    $path = market_reviews_path();
    $rows = admin_read_jsonl($path);
    $kept = [];
    $found = false;
    foreach ($rows as $row) {
        if ((string)($row['appId'] ?? '') === $appId && (string)($row['ownerKey'] ?? '') === $ownerKey) {
            $found = true;
            continue;
        }
        $kept[] = $row;
    }
    if (!$found) return [false, '找不到这条评价。'];
    if (!admin_write_jsonl($path, $kept)) return [false, '写入评价文件失败。'];
    return [true, '已删除评价。'];
}

// ---------------------------------------------------------------- 展示辅助

function admin_fmt_size(int|float $bytes): string
{
    $b = (float)$bytes;
    if ($b >= 1024 * 1024) return number_format($b / 1024 / 1024, 2) . ' MB';
    if ($b >= 1024) return number_format($b / 1024, 1) . ' KB';
    return (string)(int)$b . ' B';
}

function admin_fmt_time(int $ts): string
{
    return $ts > 0 ? date('Y-m-d H:i', $ts) : '—';
}

function admin_app_name_map(): array
{
    $map = [];
    foreach (admin_market_apps() as $app) $map[(string)$app['id']] = (string)$app['name'];
    foreach (admin_market_submissions() as $row) {
        $map[(string)($row['id'] ?? '')] = (string)($row['name'] ?? '');
    }
    return $map;
}
