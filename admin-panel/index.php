<?php
declare(strict_types=1);

// 极宇训练器 · 服务器管理后台
// 部署位置：站点根 /admin/index.php
// 数据：../update-server（聊天室 chat/、应用市场 market/、管理员口令 admin-password.php）

define('ADMIN_PANEL', 1);
require_once __DIR__ . '/lib.php';

$https = !empty($_SERVER['HTTPS']) && $_SERVER['HTTPS'] !== 'off';
$scriptDir = rtrim(str_replace('\\', '/', dirname((string)($_SERVER['SCRIPT_NAME'] ?? '/admin/index.php'))), '/');
if ($scriptDir === '.' || $scriptDir === '') $scriptDir = '';
session_set_cookie_params([
    'lifetime' => 0,
    'path' => ($scriptDir !== '' ? $scriptDir : '/') . '/',
    'httponly' => true,
    'samesite' => 'Lax',
    'secure' => $https,
]);
session_start();

// ---------------------------------------------------------------- 基础工具

function h(?string $value): string
{
    return htmlspecialchars((string)$value, ENT_QUOTES | ENT_SUBSTITUTE, 'UTF-8');
}

function csrf_token(): string
{
    if (empty($_SESSION['admin_csrf']) || !is_string($_SESSION['admin_csrf'])) {
        $_SESSION['admin_csrf'] = bin2hex(random_bytes(16));
    }
    return (string)$_SESSION['admin_csrf'];
}

function csrf_field(): string
{
    return '<input type="hidden" name="csrf" value="' . h(csrf_token()) . '">';
}

function logged_in(): bool
{
    return !empty($_SESSION['admin_logged_in']);
}

function flash(string $text, bool $ok = true): void
{
    $_SESSION['admin_flash'] = ['text' => $text, 'ok' => $ok];
}

function redirect_to(string $tab = '', string $anchor = ''): never
{
    $query = $tab !== '' ? ('?tab=' . rawurlencode($tab)) : '?';
    if ($anchor !== '') $query .= '#' . rawurlencode($anchor);
    header('Location: ' . $query);
    exit;
}

function require_login(): void
{
    if (!logged_in()) redirect_to();
}

function require_csrf(): void
{
    $sent = (string)($_POST['csrf'] ?? '');
    if ($sent === '' || !hash_equals(csrf_token(), $sent)) {
        flash('页面已过期，请刷新后再试。', false);
        redirect_to();
    }
}

function client_ip(): string
{
    return (string)($_SERVER['REMOTE_ADDR'] ?? '0.0.0.0');
}

function login_throttle_file(): string
{
    return sys_get_temp_dir() . '/dzjs_admin_login_' . substr(hash('sha256', client_ip()), 0, 16) . '.json';
}

function login_throttle_state(): array
{
    $file = login_throttle_file();
    $data = @json_decode((string)@file_get_contents($file), true);
    if (!is_array($data)) $data = [];
    $now = time();
    if (($data['blocked_until'] ?? 0) > $now) return $data;
    if (($data['window_start'] ?? 0) < $now - 600) return ['window_start' => $now, 'fails' => 0, 'blocked_until' => 0];
    return $data + ['window_start' => $now, 'fails' => 0, 'blocked_until' => 0];
}

function login_throttle_fail(): void
{
    $state = login_throttle_state();
    $state['fails'] = (int)($state['fails'] ?? 0) + 1;
    if ($state['fails'] >= 8) {
        $state['blocked_until'] = time() + 300;
        $state['fails'] = 0;
        $state['window_start'] = time();
    }
    @file_put_contents(login_throttle_file(), json_encode($state), LOCK_EX);
}

function login_throttle_reset(): void
{
    @unlink(login_throttle_file());
}

// ---------------------------------------------------------------- 下载（需登录）

$download = (string)($_GET['download'] ?? '');
if ($download !== '') {
    if (!logged_in()) { http_response_code(403); exit('未登录'); }
    $type = $download;
    $id = (string)($_GET['id'] ?? '');
    $md5 = (string)($_GET['md5'] ?? '');
    $path = '';
    $fileName = 'download.bin';
    $mime = 'application/octet-stream';
    if (in_array($type, ['pending', 'update', 'app'], true)) {
        if (!admin_valid_id($id)) { http_response_code(400); exit('参数不合法'); }
        if ($type === 'app') {
            $path = market_dir() . '/files/' . $id . '.zip';
            $fileName = $id . '.zip';
        }
        else {
            $row = null;
            foreach (market_read_submissions() as $item) {
                if ((string)($item['id'] ?? '') === $id) { $row = $item; break; }
            }
            if ($row === null) { http_response_code(404); exit('找不到记录'); }
            if ($type === 'update') {
                $up = (isset($row['pendingUpdate']) && is_array($row['pendingUpdate'])) ? $row['pendingUpdate'] : null;
                if ($up === null || empty($up['hasFile'])) { http_response_code(404); exit('这次更新没有替换安装包'); }
                $rel = admin_market_rel((string)($up['file'] ?? ''));
                $path = $rel !== '' ? market_dir() . '/' . $rel : '';
                $fileName = $id . '-update.zip';
            }
            else {
                $rel = admin_market_rel((string)($row['file'] ?? ''));
                $path = $rel !== '' ? market_dir() . '/' . $rel : '';
                $fileName = $id . '-pending.zip';
            }
        }
        $mime = 'application/zip';
    }
    elseif ($type === 'chatfile') {
        if (!preg_match('/^[0-9a-f]{32}$/', $md5)) { http_response_code(400); exit('参数不合法'); }
        $path = admin_chat_dir() . '/files/' . $md5;
        $fileName = $md5;
        foreach (admin_read_jsonl(admin_chat_dir() . '/files.php') as $item) {
            if ((string)($item['md5'] ?? '') === $md5) {
                $rawName = basename((string)($item['name'] ?? $md5));
                if ($rawName !== '') $fileName = $rawName;
                break;
            }
        }
    }
    else {
        http_response_code(400);
        exit('参数不合法');
    }
    $realBase = realpath(market_dir());
    if ($type !== 'chatfile') {
        $realPath = realpath($path);
        if ($realPath === false || !is_file($realPath) || $realBase === false || strpos($realPath, $realBase . DIRECTORY_SEPARATOR) !== 0) {
            http_response_code(404);
            exit('文件不存在');
        }
        $path = $realPath;
    }
    else {
        $realPath = realpath($path);
        if ($realPath === false || !is_file($realPath)) { http_response_code(404); exit('文件不存在'); }
        $path = $realPath;
    }
    $asciiName = preg_replace('/[^\x20-\x7E]/', '_', str_replace(['"', '/', '\\'], '_', $fileName));
    if ($asciiName === '' || $asciiName === null) $asciiName = 'download.bin';
    header('Content-Type: ' . $mime);
    header('Content-Length: ' . (string)filesize($path));
    header('Content-Disposition: attachment; filename="' . $asciiName . '"; filename*=UTF-8\'\'' . rawurlencode($fileName));
    header('X-Content-Type-Options: nosniff');
    header('Cache-Control: no-store');
    readfile($path);
    exit;
}

// ---------------------------------------------------------------- POST 处理

$action = (string)($_POST['action'] ?? '');
if ($action === 'login') {
    $state = login_throttle_state();
    $wait = (int)($state['blocked_until'] ?? 0) - time();
    $password = admin_password();
    if ($wait > 0) {
        flash('尝试次数过多，请 ' . (int)ceil($wait / 60) . ' 分钟后再试。', false);
        redirect_to();
    }
    if ($password === '') {
        flash('服务器未配置管理口令：请创建 update-server/admin-password.php 或设置 UPDATE_ADMIN_PASSWORD。', false);
        redirect_to();
    }
    if (!hash_equals($password, (string)($_POST['password'] ?? ''))) {
        login_throttle_fail();
        usleep(400000);
        flash('口令错误。', false);
        redirect_to();
    }
    login_throttle_reset();
    session_regenerate_id(true);
    $_SESSION['admin_logged_in'] = true;
    $_SESSION['admin_csrf'] = bin2hex(random_bytes(16));
    flash('登录成功。');
    redirect_to();
}
if ($action === 'logout') {
    $_SESSION = [];
    if (ini_get('session.use_cookies')) {
        $params = session_get_cookie_params();
        setcookie(session_name(), '', time() - 42000, $params['path'], $params['domain'], (bool)$params['secure'], (bool)$params['httponly']);
    }
    session_destroy();
    header('Location: ?');
    exit;
}

if ($action !== '') {
    require_login();
    require_csrf();
    $result = [false, '未知操作。'];
    $back = '';
    switch ($action) {
        case 'app_approve':
            $result = admin_market_approve((string)($_POST['id'] ?? ''));
            $back = 'market';
            break;
        case 'app_reject':
            $result = admin_market_reject((string)($_POST['id'] ?? ''), (string)($_POST['note'] ?? ''));
            $back = 'market';
            break;
        case 'app_delete':
            $result = admin_market_delete((string)($_POST['id'] ?? ''));
            $back = 'market';
            break;
        case 'user_delete':
            $result = admin_chat_delete_user((string)($_POST['name'] ?? ''));
            $back = 'users';
            break;
        case 'message_delete':
            $result = admin_chat_delete_message((int)($_POST['id'] ?? 0));
            $back = 'messages';
            break;
        case 'messages_clear':
            $result = admin_chat_clear_messages();
            $back = 'messages';
            break;
        case 'file_delete':
            $result = admin_chat_delete_file((string)($_POST['md5'] ?? ''));
            $back = 'files';
            break;
        case 'review_delete':
            $result = admin_delete_review((string)($_POST['appId'] ?? ''), (string)($_POST['owner'] ?? ''));
            $back = 'reviews';
            break;
        case 'password':
            $new = (string)($_POST['new'] ?? '');
            $confirm = (string)($_POST['confirm'] ?? '');
            if ($new !== $confirm) {
                $result = [false, '两次输入的新口令不一致。'];
            }
            else {
                $result = admin_change_password((string)($_POST['old'] ?? ''), $new);
            }
            $back = 'system';
            break;
    }
    flash($result[1], $result[0]);
    redirect_to($back);
}

// ---------------------------------------------------------------- 页面数据

$logged = logged_in();
$tab = (string)($_GET['tab'] ?? 'overview');
if (!$logged) $tab = 'login';
if (!in_array($tab, ['overview', 'market', 'users', 'messages', 'files', 'reviews', 'system'], true)) $tab = 'overview';

$flashMessage = $_SESSION['admin_flash'] ?? null;
unset($_SESSION['admin_flash']);

$updatesDir = admin_update_dir();
$pendingUploads = [];
$pendingUpdates = [];
$approvedApps = [];
$rejectedApps = [];
$officialApps = [];
$pendingUploadCount = 0;
$pendingUpdateCount = 0;

$chatUsers = [];
$chatOnline = [];
$chatMessages = [];
$chatFiles = [];
$chatFileRefs = [];
$reviews = [];
$appNames = [];
$manifest = ['version' => '', 'notes' => '', 'url' => '', 'sha256' => ''];

if ($logged) {
    $officialApps = admin_market_apps();
    foreach (admin_market_submissions() as $row) {
        $appNames[(string)($row['id'] ?? '')] = (string)($row['name'] ?? '');
        $status = (string)($row['status'] ?? '');
        if (!empty($row['pendingUpdate']) && is_array($row['pendingUpdate'])) {
            $pendingUpdates[] = $row;
        }
        if ($status === 'pending') $pendingUploads[] = $row;
        elseif ($status === 'approved') $approvedApps[] = $row;
        else $rejectedApps[] = $row;
    }
    foreach ($officialApps as $app) $appNames[(string)$app['id']] = (string)$app['name'];
    $pendingUploadCount = count($pendingUploads);
    $pendingUpdateCount = count($pendingUpdates);

    $chatUsers = admin_chat_users();
    $chatOnline = admin_chat_online_names();
    $chatMessages = admin_chat_messages();
    $chatFiles = admin_chat_files();
    foreach ($chatMessages as $msg) {
        if (!empty($msg['file']) && is_array($msg['file'])) {
            $m = (string)($msg['file']['md5'] ?? '');
            if ($m !== '') $chatFileRefs[$m] = ($chatFileRefs[$m] ?? 0) + 1;
        }
    }
    $reviews = admin_reviews();
    usort($reviews, static function (array $a, array $b): int {
        return (int)($b['t'] ?? 0) - (int)($a['t'] ?? 0);
    });
    $manifestRaw = @file_get_contents($updatesDir . '/manifest.json');
    $decoded = is_string($manifestRaw) ? json_decode($manifestRaw, true) : null;
    if (is_array($decoded)) {
        foreach (['version', 'notes', 'url', 'sha256'] as $key) {
            $manifest[$key] = is_scalar($decoded[$key] ?? null) ? (string)$decoded[$key] : '';
        }
    }
}

$fileStats = ['count' => 0, 'bytes' => 0];
foreach ($chatFiles as $row) {
    ++$fileStats['count'];
    $fileStats['bytes'] += (int)($row['_diskSize'] ?? 0);
}

$navItems = [
    'overview' => '概览',
    'market' => '应用审核',
    'users' => '用户',
    'messages' => '聊天消息',
    'files' => '聊天文件',
    'reviews' => '评分反馈',
    'system' => '系统',
];
?>
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="robots" content="noindex,nofollow">
<title>服务器后台 · 极宇训练器</title>
<style>
:root{--bg:#f1f4f6;--card:#fff;--text:#1c2430;--muted:#5f6b7a;--line:#e2e8ee;--accent:#0b6b5f;--accent-soft:#e3f2ef;--warn:#92500b;--warn-bg:#fdf0cf;--danger:#b3261e;--danger-bg:#fde3e0;--ok:#0f6b45;--ok-bg:#d9f2e5;--field:#f7f9fa;--shadow:0 1px 2px rgba(15,23,42,.05),0 4px 14px rgba(15,23,42,.04)}
@media (prefers-color-scheme:dark){:root{--bg:#0f1418;--card:#181f25;--text:#e7edf3;--muted:#93a1b1;--line:#2a343e;--accent:#5bd5c6;--accent-soft:#123531;--warn:#f6c453;--warn-bg:#3a2c0c;--danger:#f58b7f;--danger-bg:#3c1714;--ok:#5fd39f;--ok-bg:#0e3324;--field:#11181d;--shadow:none}}
*{box-sizing:border-box}
html,body{margin:0;padding:0}
body{background:var(--bg);color:var(--text);font:14px/1.55 -apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",sans-serif;-webkit-font-smoothing:antialiased}
a{color:var(--accent)}
code{font-family:ui-monospace,Consolas,Menlo,monospace;font-size:12px;background:var(--field);padding:1px 5px;border-radius:4px;word-break:break-all}
.topbar{position:sticky;top:0;z-index:10;background:var(--card);border-bottom:1px solid var(--line);box-shadow:var(--shadow)}
.topbar-inner{max-width:1180px;margin:0 auto;padding:10px 18px;display:flex;align-items:center;gap:14px;flex-wrap:wrap}
.brand{font-weight:700;font-size:15px;letter-spacing:.2px;white-space:nowrap}
.brand span{color:var(--accent)}
.tabs{display:flex;gap:4px;flex-wrap:wrap;flex:1}
.tabs a{display:inline-flex;align-items:center;gap:6px;padding:7px 12px;border-radius:8px;color:var(--muted);text-decoration:none;font-weight:500;white-space:nowrap}
.tabs a:hover{background:var(--field);color:var(--text)}
.tabs a.active{background:var(--accent-soft);color:var(--accent)}
.badge{display:inline-block;min-width:18px;padding:0 5px;border-radius:9px;background:var(--warn-bg);color:var(--warn);font-size:11px;font-weight:700;text-align:center;line-height:18px}
.top-actions{display:flex;align-items:center;gap:10px;font-size:12px;white-space:nowrap}
.top-actions a{color:var(--muted);text-decoration:none}
.top-actions a:hover{color:var(--accent)}
main{max-width:1180px;margin:0 auto;padding:18px}
.notice{padding:10px 14px;border-radius:10px;margin-bottom:14px;font-weight:500;border:1px solid transparent;word-break:break-word}
.notice.ok{background:var(--ok-bg);color:var(--ok);border-color:color-mix(in srgb,var(--ok) 25%,transparent)}
.notice.error{background:var(--danger-bg);color:var(--danger);border-color:color-mix(in srgb,var(--danger) 25%,transparent)}
h2{font-size:16px;margin:22px 0 10px}
h2:first-child{margin-top:0}
h3{font-size:14px;margin:0}
.muted{color:var(--muted)}
.small{font-size:12px}
.stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px;margin-bottom:18px}
.stat{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px;box-shadow:var(--shadow)}
.stat .label{font-size:12px;color:var(--muted);margin-bottom:4px}
.stat .value{font-size:24px;font-weight:700;font-variant-numeric:tabular-nums}
.stat .sub{font-size:12px;color:var(--muted);margin-top:2px}
.panel{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px;box-shadow:var(--shadow);margin-bottom:12px}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px;box-shadow:var(--shadow);margin-bottom:12px}
.card-head{display:flex;align-items:center;gap:10px;flex-wrap:wrap;margin-bottom:6px}
.card-head .spacer{flex:1}
.pill{display:inline-block;padding:2px 8px;border-radius:999px;font-size:11px;font-weight:700;white-space:nowrap}
.pill.warn{background:var(--warn-bg);color:var(--warn)}
.pill.ok{background:var(--ok-bg);color:var(--ok)}
.pill.err{background:var(--danger-bg);color:var(--danger)}
.pill.info{background:var(--accent-soft);color:var(--accent)}
.meta{color:var(--muted);font-size:12px;display:flex;gap:6px 14px;flex-wrap:wrap}
.summary{margin:8px 0 4px;font-weight:500}
pre.desc{margin:8px 0 0;padding:10px 12px;background:var(--field);border-radius:8px;white-space:pre-wrap;word-break:break-word;font:12px/1.6 ui-monospace,Consolas,monospace;color:var(--text)}
details{margin-top:8px}
details summary{cursor:pointer;color:var(--accent);font-size:12px;user-select:none}
.actions{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-top:12px}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;padding:7px 13px;border-radius:8px;border:1px solid var(--line);background:var(--field);color:var(--text);font-size:13px;font-weight:600;text-decoration:none;cursor:pointer;white-space:nowrap}
.btn:hover{border-color:var(--accent);color:var(--accent)}
.btn.primary{background:var(--accent);border-color:var(--accent);color:#fff}
.btn.primary:hover{filter:brightness(1.08);color:#fff}
.btn.danger{background:var(--danger-bg);border-color:transparent;color:var(--danger)}
.btn.danger:hover{filter:brightness(.97);color:var(--danger)}
.btn.small{padding:4px 9px;font-size:12px}
form.inline{display:inline-flex;gap:8px;align-items:center;flex-wrap:wrap;margin:0}
input[type=text],input[type=password],input[type=search],select,textarea{background:var(--field);border:1px solid var(--line);border-radius:8px;padding:7px 10px;color:var(--text);font:inherit;outline:none}
input:focus,select:focus,textarea:focus{border-color:var(--accent)}
input[name=note]{min-width:220px;flex:1}
.table-wrap{overflow-x:auto;background:var(--card);border:1px solid var(--line);border-radius:12px;box-shadow:var(--shadow)}
table{width:100%;border-collapse:collapse;font-size:13px}
th,td{padding:9px 12px;text-align:left;vertical-align:top;border-bottom:1px solid var(--line)}
th{font-size:12px;color:var(--muted);font-weight:600;white-space:nowrap;background:var(--field)}
tr:last-child td{border-bottom:none}
td.num,th.num{text-align:right;font-variant-numeric:tabular-nums;white-space:nowrap}
td.nowrap,th.nowrap{white-space:nowrap}
.msg-text{white-space:pre-wrap;word-break:break-word;max-width:520px}
.attach{display:inline-flex;align-items:center;gap:6px;margin-top:3px;padding:2px 8px;border-radius:6px;background:var(--accent-soft);color:var(--accent);font-size:12px}
.stars{color:#d98a00;letter-spacing:1px;white-space:nowrap}
.login-box{max-width:380px;margin:9vh auto 0;background:var(--card);border:1px solid var(--line);border-radius:16px;padding:26px 26px 22px;box-shadow:var(--shadow)}
.login-box h1{font-size:18px;margin:0 0 4px}
.login-box p{margin:0 0 18px;color:var(--muted);font-size:13px}
.login-box label{display:block;font-size:12px;font-weight:600;margin:12px 0 5px}
.login-box input{width:100%}
.login-box .btn{width:100%;margin-top:16px;padding:9px}
.field-row{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:10px}
.field label{display:block;font-size:12px;font-weight:600;margin-bottom:4px;color:var(--muted)}
.field input{width:100%}
.kv{display:grid;grid-template-columns:120px 1fr;gap:6px 14px;font-size:13px}
.kv dt{color:var(--muted)}
.kv dd{margin:0;word-break:break-all}
.diff{display:grid;grid-template-columns:90px 1fr;gap:4px 10px;font-size:12px;margin-top:8px}
.diff dt{color:var(--muted)}
.diff dd{margin:0;word-break:break-word}
.diff .old{color:var(--muted);text-decoration:line-through}
.diff .new{color:var(--ok);font-weight:600}
.toolbar{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-bottom:10px}
.toolbar .spacer{flex:1}
.empty{padding:26px;text-align:center;color:var(--muted);background:var(--card);border:1px dashed var(--line);border-radius:12px;margin-bottom:12px}
footer{max-width:1180px;margin:0 auto;padding:8px 18px 26px;color:var(--muted);font-size:12px}
@media (max-width:720px){main{padding:12px}.kv{grid-template-columns:1fr}.topbar-inner{padding:8px 12px}}
</style>
</head>
<body>

<?php if (!$logged): ?>
<div class="login-box">
    <h1>服务器后台 <span style="color:var(--accent)">极宇训练器</span></h1>
    <p>聊天室 · 应用市场 · 评分 · 用户管理</p>
    <?php if ($flashMessage): ?>
        <div class="notice <?= $flashMessage['ok'] ? 'ok' : 'error' ?>"><?= h($flashMessage['text']) ?></div>
    <?php endif; ?>
    <form method="post">
        <input type="hidden" name="action" value="login">
        <?= csrf_field() ?>
        <label for="password">管理员口令</label>
        <input id="password" name="password" type="password" autocomplete="current-password" autofocus required>
        <button class="btn primary" type="submit">登录</button>
    </form>
    <p class="small" style="margin-top:14px">与 <code>/update-server/admin.php</code> 共用同一口令（<code>update-server/admin-password.php</code>）。</p>
</div>
<?php else: ?>
<header class="topbar">
    <div class="topbar-inner">
        <div class="brand">极宇训练器 <span>后台</span></div>
        <nav class="tabs">
            <?php foreach ($navItems as $key => $label): ?>
                <?php $count = $key === 'market' ? ($pendingUploadCount + $pendingUpdateCount) : 0; ?>
                <a href="?tab=<?= h($key) ?>" class="<?= $tab === $key ? 'active' : '' ?>"><?= h($label) ?><?php if ($count > 0): ?><span class="badge"><?= $count ?></span><?php endif; ?></a>
            <?php endforeach; ?>
        </nav>
        <div class="top-actions">
            <a href="../update-server/admin.php" target="_blank" rel="noopener">发布后台</a>
            <a href="../" target="_blank" rel="noopener">官网</a>
            <form method="post" class="inline"><input type="hidden" name="action" value="logout"><?= csrf_field() ?><button class="btn small" type="submit">退出</button></form>
        </div>
    </div>
</header>
<main>
<?php if ($flashMessage): ?>
    <div class="notice <?= $flashMessage['ok'] ? 'ok' : 'error' ?>"><?= h($flashMessage['text']) ?></div>
<?php endif; ?>

<?php if ($tab === 'overview'): ?>
    <div class="stats">
        <div class="stat"><div class="label">待审上传</div><div class="value"><?= $pendingUploadCount ?></div><div class="sub"><a href="?tab=market">去审核</a></div></div>
        <div class="stat"><div class="label">待审更新</div><div class="value"><?= $pendingUpdateCount ?></div><div class="sub"><a href="?tab=market">去审核</a></div></div>
        <div class="stat"><div class="label">已上架（账号上传）</div><div class="value"><?= count($approvedApps) ?></div><div class="sub">官方清单 <?= count($officialApps) ?> 个</div></div>
        <div class="stat"><div class="label">注册用户</div><div class="value"><?= count($chatUsers) ?></div><div class="sub">当前在线 <?= count($chatOnline) ?></div></div>
        <div class="stat"><div class="label">聊天消息</div><div class="value"><?= count($chatMessages) ?></div><div class="sub"><a href="?tab=messages">查看</a></div></div>
        <div class="stat"><div class="label">聊天文件（14 天）</div><div class="value"><?= $fileStats['count'] ?></div><div class="sub"><?= h(admin_fmt_size($fileStats['bytes'])) ?></div></div>
        <div class="stat"><div class="label">评分评价</div><div class="value"><?= count($reviews) ?></div><div class="sub"><a href="?tab=reviews">查看</a></div></div>
    </div>
    <?php if ($pendingUploadCount + $pendingUpdateCount === 0): ?>
        <div class="empty">没有待审核的应用或更新。</div>
    <?php else: ?>
        <div class="panel">
            <div class="muted">有 <?= $pendingUploadCount ?> 个上传、<?= $pendingUpdateCount ?> 个更新等待审核。</div>
            <div class="actions"><a class="btn primary" href="?tab=market">前往应用审核</a></div>
        </div>
    <?php endif; ?>
    <div class="panel">
        <div class="kv">
            <dt>当前更新器版本</dt><dd><?= h($manifest['version'] !== '' ? $manifest['version'] : '未知') ?></dd>
            <dt>发布 / 同步</dt><dd><a href="../update-server/admin.php" target="_blank" rel="noopener">打开发布后台</a>（上传更新器、同步站点与发布包）</dd>
            <dt>数据目录</dt><dd><code>update-server/chat</code> · <code>update-server/market</code></dd>
        </div>
    </div>
<?php endif; ?>

<?php if ($tab === 'market'): ?>
    <h2>待审上传（<?= count($pendingUploads) ?>）</h2>
    <?php if (!$pendingUploads): ?>
        <div class="empty">没有待审上传。</div>
    <?php endif; ?>
    <?php foreach ($pendingUploads as $row): ?>
        <?php $id = (string)($row['id'] ?? ''); $name = (string)($row['name'] ?? ''); ?>
        <div class="card">
            <div class="card-head">
                <h3><?= h($name) ?></h3>
                <span class="pill warn">待审上传</span>
                <span class="spacer"></span>
                <span class="muted small"><?= h($id) ?> · <?= h(admin_fmt_time((int)($row['created'] ?? 0))) ?></span>
            </div>
            <div class="meta">
                <span>v<?= h((string)($row['version'] ?? '')) ?></span>
                <span>上传者 <?= h((string)($row['owner'] ?? '')) ?></span>
                <span><?= h(admin_fmt_size((int)($row['size'] ?? 0))) ?></span>
                <span>启动程序 <code><?= h((string)($row['exe'] ?? '') !== '' ? (string)$row['exe'] : '未指定') ?></code></span>
            </div>
            <p class="summary"><?= h((string)($row['summary'] ?? '')) ?></p>
            <?php if ((string)($row['desc'] ?? '') !== ''): ?>
                <pre class="desc"><?= h((string)$row['desc']) ?></pre>
            <?php endif; ?>
            <details>
                <summary>SHA-256 与文件</summary>
                <pre class="desc">SHA-256: <?= h((string)($row['sha256'] ?? '')) ?>
文件: <?= h((string)($row['file'] ?? '')) ?></pre>
            </details>
            <div class="actions">
                <a class="btn" href="?download=pending&amp;id=<?= h($id) ?>">下载 ZIP 核对</a>
                <form method="post" class="inline">
                    <input type="hidden" name="action" value="app_approve"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <button class="btn primary" type="submit">通过并上架</button>
                </form>
                <form method="post" class="inline" onsubmit="return confirm('确定驳回这个上传吗？');">
                    <input type="hidden" name="action" value="app_reject"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <input type="text" name="note" maxlength="200" placeholder="驳回原因（会显示在上传者那里）">
                    <button class="btn danger" type="submit">驳回</button>
                </form>
            </div>
        </div>
    <?php endforeach; ?>

    <h2>待审更新（<?= count($pendingUpdates) ?>）</h2>
    <?php if (!$pendingUpdates): ?>
        <div class="empty">没有待审更新。</div>
    <?php endif; ?>
    <?php foreach ($pendingUpdates as $row): ?>
        <?php
        $id = (string)($row['id'] ?? '');
        $up = is_array($row['pendingUpdate'] ?? null) ? $row['pendingUpdate'] : [];
        $changed = [];
        foreach (['name' => '名称', 'version' => '版本', 'summary' => '一句话简介', 'desc' => '详细说明', 'exe' => '启动程序', 'sha256' => 'SHA-256', 'size' => '大小'] as $field => $label) {
            if (!array_key_exists($field, $up)) continue;
            $oldValue = (string)($row[$field] ?? '');
            $newValue = (string)$up[$field];
            if ($field === 'size') { $oldValue = admin_fmt_size((int)$row[$field]); $newValue = admin_fmt_size((int)$up[$field]); }
            if ($oldValue !== $newValue) $changed[$label] = [$oldValue, $newValue];
        }
        ?>
        <div class="card">
            <div class="card-head">
                <h3><?= h((string)($row['name'] ?? '')) ?></h3>
                <span class="pill warn">待审更新</span>
                <span class="spacer"></span>
                <span class="muted small"><?= h($id) ?> · 提交于 <?= h(admin_fmt_time((int)($up['created'] ?? 0))) ?></span>
            </div>
            <div class="meta">
                <span>当前 v<?= h((string)($row['version'] ?? '')) ?> → 新 v<?= h((string)($up['version'] ?? '')) ?></span>
                <span>上传者 <?= h((string)($row['owner'] ?? '')) ?></span>
                <span><?= !empty($up['hasFile']) ? '更换安装包（' . h(admin_fmt_size((int)($up['size'] ?? 0))) . '）' : '仅修改资料，未更换安装包' ?></span>
            </div>
            <?php if ($changed): ?>
                <dl class="diff">
                    <?php foreach ($changed as $label => [$oldValue, $newValue]): ?>
                        <dt><?= h($label) ?></dt>
                        <dd><?php if ($oldValue !== ''): ?><span class="old"><?= h($oldValue) ?></span> → <?php endif; ?><span class="new"><?= h($newValue) ?></span></dd>
                    <?php endforeach; ?>
                </dl>
            <?php else: ?>
                <div class="muted small" style="margin-top:8px">资料没有变化，只更新了安装包或重复提交。</div>
            <?php endif; ?>
            <div class="actions">
                <?php if (!empty($up['hasFile'])): ?>
                    <a class="btn" href="?download=update&amp;id=<?= h($id) ?>">下载新 ZIP 核对</a>
                <?php endif; ?>
                <form method="post" class="inline">
                    <input type="hidden" name="action" value="app_approve"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <button class="btn primary" type="submit">通过更新</button>
                </form>
                <form method="post" class="inline" onsubmit="return confirm('确定驳回这次更新吗？旧版本会继续在线。');">
                    <input type="hidden" name="action" value="app_reject"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <input type="text" name="note" maxlength="200" placeholder="驳回原因（会显示在上传者那里）">
                    <button class="btn danger" type="submit">驳回更新</button>
                </form>
            </div>
        </div>
    <?php endforeach; ?>

    <h2>已上架（账号上传，<?= count($approvedApps) ?>）</h2>
    <?php if (!$approvedApps): ?>
        <div class="empty">暂无账号上传的应用。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th>应用</th><th>版本</th><th>上传者</th><th class="num">大小</th><th>更新时间</th><th>更新状态</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($approvedApps as $row): ?>
                    <?php $id = (string)($row['id'] ?? ''); ?>
                    <tr>
                        <td><b><?= h((string)($row['name'] ?? '')) ?></b><div class="muted small"><?= h($id) ?> · <?= h((string)($row['summary'] ?? '')) ?></div></td>
                        <td class="nowrap">v<?= h((string)($row['version'] ?? '')) ?></td>
                        <td class="nowrap"><?= h((string)($row['owner'] ?? '')) ?></td>
                        <td class="num"><?= h(admin_fmt_size((int)($row['size'] ?? 0))) ?></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($row['updated'] ?? 0))) ?></td>
                        <td>
                            <?php if ((string)($row['updateNote'] ?? '') !== ''): ?>
                                <span class="pill err">上次更新被驳回</span>
                                <div class="muted small">v<?= h((string)($row['updateVersion'] ?? '')) ?>：<?= h((string)$row['updateNote']) ?></div>
                            <?php else: ?>
                                <span class="muted">正常</span>
                            <?php endif; ?>
                        </td>
                        <td class="nowrap">
                            <a class="btn small" href="?download=app&amp;id=<?= h($id) ?>">下载</a>
                            <form method="post" class="inline" onsubmit="return confirm('彻底删除这个应用记录、安装包和它的评分？不可恢复。');">
                                <input type="hidden" name="action" value="app_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= h($id) ?>">
                                <button class="btn danger small" type="submit">删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>

    <h2>已驳回（<?= count($rejectedApps) ?>）</h2>
    <?php if (!$rejectedApps): ?>
        <div class="empty">没有已驳回的记录。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th>应用</th><th>版本</th><th>上传者</th><th>驳回原因</th><th>时间</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($rejectedApps as $row): ?>
                    <?php $id = (string)($row['id'] ?? ''); ?>
                    <tr>
                        <td><b><?= h((string)($row['name'] ?? '')) ?></b><div class="muted small"><?= h($id) ?></div></td>
                        <td class="nowrap">v<?= h((string)($row['version'] ?? '')) ?></td>
                        <td class="nowrap"><?= h((string)($row['owner'] ?? '')) ?></td>
                        <td><?= h((string)($row['note'] ?? '')) ?></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($row['updated'] ?? 0))) ?></td>
                        <td class="nowrap">
                            <form method="post" class="inline" onsubmit="return confirm('彻底删除这条记录？不可恢复。');">
                                <input type="hidden" name="action" value="app_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= h($id) ?>">
                                <button class="btn danger small" type="submit">删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>

    <h2>官方清单（market.json，只读）</h2>
    <div class="table-wrap">
        <table>
            <thead><tr><th>应用</th><th>版本</th><th>作者</th><th class="num">大小</th><th>更新日期</th><th>文件</th></tr></thead>
            <tbody>
            <?php foreach ($officialApps as $app): ?>
                <tr>
                    <td><b><?= h((string)$app['name']) ?></b><div class="muted small"><?= h((string)$app['id']) ?> · <?= h((string)$app['summary']) ?></div></td>
                    <td class="nowrap">v<?= h((string)$app['version']) ?></td>
                    <td class="nowrap"><?= h((string)$app['author']) ?></td>
                    <td class="num"><?= h(admin_fmt_size((int)$app['size'])) ?></td>
                    <td class="nowrap"><?= h((string)$app['updated']) ?></td>
                    <td><code><?= h((string)$app['url']) ?></code></td>
                </tr>
            <?php endforeach; ?>
            <?php if (!$officialApps): ?><tr><td colspan="6" class="muted">empty</td></tr><?php endif; ?>
            </tbody>
        </table>
    </div>
    <p class="muted small">官方条目由服务器上的 <code>update-server/market/market.json</code> 手工维护，这里只读。</p>
<?php endif; ?>

<?php if ($tab === 'users'): ?>
    <h2>注册用户（<?= count($chatUsers) ?>）</h2>
    <?php if (!$chatUsers): ?>
        <div class="empty">还没有注册用户。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th>昵称</th><th>状态</th><th>注册时间</th><th>注册 IP 指纹</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($chatUsers as $user): ?>
                    <?php
                    $name = (string)($user['name'] ?? '');
                    $key = (string)($user['key'] ?? chat_name_key($name));
                    $online = isset($chatOnline[$key]);
                    ?>
                    <tr>
                        <td><b><?= h($name) ?></b></td>
                        <td class="nowrap"><?= $online ? '<span class="pill ok">在线</span>' : '<span class="pill info">离线</span>' ?></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($user['created'] ?? 0))) ?></td>
                        <td><code><?= h((string)($user['ip'] ?? '')) ?></code></td>
                        <td class="nowrap">
                            <form method="post" class="inline" onsubmit="return confirm('确定删除账号 <?= h($name) ?> 吗？其发布的应用与历史消息不会自动删除。');">
                                <input type="hidden" name="action" value="user_delete"><?= csrf_field() ?>
                                <input type="hidden" name="name" value="<?= h($name) ?>">
                                <button class="btn danger small" type="submit">删除账号</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>
    <p class="muted small">删除账号不会删除其已上传的应用、评分和历史聊天消息；被删账号无法再登录。</p>
<?php endif; ?>

<?php if ($tab === 'messages'): ?>
    <?php
    $q = trim((string)($_GET['q'] ?? ''));
    $scope = (string)($_GET['scope'] ?? 'all');
    if (!in_array($scope, ['all', 'public', 'private'], true)) $scope = 'all';
    $filtered = [];
    foreach ($chatMessages as $msg) {
        $to = (string)($msg['to'] ?? '');
        if ($scope === 'public' && $to !== '') continue;
        if ($scope === 'private' && $to === '') continue;
        if ($q !== '') {
            $haystack = (string)($msg['name'] ?? '') . ' ' . (string)($msg['text'] ?? '') . ' ' . $to;
            if (!empty($msg['file']) && is_array($msg['file'])) $haystack .= ' ' . (string)($msg['file']['name'] ?? '');
            if (mb_stripos($haystack, $q) === false) continue;
        }
        $filtered[] = $msg;
    }
    $filtered = array_reverse($filtered);
    $totalFiltered = count($filtered);
    $shown = array_slice($filtered, 0, 200);
    ?>
    <h2>聊天消息（共 <?= count($chatMessages) ?> 条）</h2>
    <div class="toolbar">
        <form method="get" class="inline">
            <input type="hidden" name="tab" value="messages">
            <input type="search" name="q" value="<?= h($q) ?>" placeholder="搜索昵称、内容或文件名">
            <select name="scope">
                <option value="all" <?= $scope === 'all' ? 'selected' : '' ?>>全部</option>
                <option value="public" <?= $scope === 'public' ? 'selected' : '' ?>>公共大厅</option>
                <option value="private" <?= $scope === 'private' ? 'selected' : '' ?>>私聊</option>
            </select>
            <button class="btn" type="submit">筛选</button>
        </form>
        <span class="spacer"></span>
        <form method="post" class="inline" onsubmit="return confirm('确定清空全部聊天消息吗？不可恢复。');">
            <input type="hidden" name="action" value="messages_clear"><?= csrf_field() ?>
            <button class="btn danger" type="submit">清空全部消息</button>
        </form>
    </div>
    <?php if ($totalFiltered > count($shown)): ?>
        <p class="muted small">共匹配 <?= $totalFiltered ?> 条，下面只显示最新 200 条；可用搜索或筛选缩小范围。</p>
    <?php endif; ?>
    <?php if (!$shown): ?>
        <div class="empty">没有符合条件的消息。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th class="num">#</th><th>时间</th><th>发送者</th><th>范围</th><th>内容</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($shown as $msg): ?>
                    <?php $to = (string)($msg['to'] ?? ''); $file = (!empty($msg['file']) && is_array($msg['file'])) ? $msg['file'] : null; ?>
                    <tr>
                        <td class="num"><?= (int)($msg['id'] ?? 0) ?></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($msg['t'] ?? 0))) ?></td>
                        <td class="nowrap"><b><?= h((string)($msg['name'] ?? '')) ?></b></td>
                        <td class="nowrap"><?= $to === '' ? '<span class="pill info">大厅</span>' : '私聊 → <b>' . h($to) . '</b>' ?></td>
                        <td>
                            <?php if ((string)($msg['text'] ?? '') !== ''): ?><div class="msg-text"><?= h((string)$msg['text']) ?></div><?php endif; ?>
                            <?php if ($file !== null): ?>
                                <div class="attach"><?= (string)($file['kind'] ?? '') === 'image' ? '图片' : '文件' ?> · <?= h((string)($file['name'] ?? '')) ?> · <?= h(admin_fmt_size((int)($file['size'] ?? 0))) ?></div>
                            <?php endif; ?>
                        </td>
                        <td class="nowrap">
                            <form method="post" class="inline" onsubmit="return confirm('删除这条消息？');">
                                <input type="hidden" name="action" value="message_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= (int)($msg['id'] ?? 0) ?>">
                                <button class="btn danger small" type="submit">删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>
<?php endif; ?>

<?php if ($tab === 'files'): ?>
    <h2>聊天文件（<?= count($chatFiles) ?> 个 · <?= h(admin_fmt_size($fileStats['bytes'])) ?>）</h2>
    <p class="muted small">文件按 MD5 去重保存，超过 14 天由聊天室自动清理；这里手动删除会同时删掉磁盘文件，引用它的消息将显示已过期。</p>
    <?php if (!$chatFiles): ?>
        <div class="empty">暂无聊天文件。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th>文件名</th><th>类型</th><th class="num">大小</th><th>MD5</th><th>上传时间</th><th>到期时间</th><th class="num">引用</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($chatFiles as $md5 => $row): ?>
                    <?php
                    $t = (int)($row['t'] ?? 0);
                    $expireAt = $t + ADMIN_CHAT_FILE_TTL;
                    $expiredSoon = $expireAt < time();
                    ?>
                    <tr>
                        <td><b><?= h((string)($row['name'] ?? '')) ?></b><?= empty($row['_exists']) ? ' <span class="pill err">磁盘缺失</span>' : '' ?></td>
                        <td class="nowrap"><?= (string)($row['kind'] ?? '') === 'image' ? '图片' : '文件' ?></td>
                        <td class="num"><?= h(admin_fmt_size((int)($row['size'] ?? 0))) ?></td>
                        <td><code><?= h((string)$md5) ?></code></td>
                        <td class="nowrap"><?= h(admin_fmt_time($t)) ?></td>
                        <td class="nowrap"><?= h(date('Y-m-d H:i', $expireAt)) ?> <?= $expiredSoon ? '<span class="pill err">已过期</span>' : '' ?></td>
                        <td class="num"><?= (int)($chatFileRefs[$md5] ?? 0) ?></td>
                        <td class="nowrap">
                            <a class="btn small" href="?download=chatfile&amp;md5=<?= h((string)$md5) ?>">下载</a>
                            <form method="post" class="inline" onsubmit="return confirm('删除聊天文件 <?= h((string)($row['name'] ?? '')) ?>？引用它的消息会变过期。');">
                                <input type="hidden" name="action" value="file_delete"><?= csrf_field() ?>
                                <input type="hidden" name="md5" value="<?= h((string)$md5) ?>">
                                <button class="btn danger small" type="submit">删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>
<?php endif; ?>

<?php if ($tab === 'reviews'): ?>
    <h2>评分反馈（<?= count($reviews) ?>）</h2>
    <?php if (!$reviews): ?>
        <div class="empty">暂无评分。</div>
    <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr><th>应用</th><th>用户</th><th>评分</th><th>评价内容</th><th>时间</th><th class="nowrap">操作</th></tr></thead>
                <tbody>
                <?php foreach ($reviews as $review): ?>
                    <?php
                    $appId = (string)($review['appId'] ?? '');
                    $rating = max(1, min(5, (int)($review['rating'] ?? 0)));
                    ?>
                    <tr>
                        <td><b><?= h($appNames[$appId] ?? $appId) ?></b><div class="muted small"><?= h($appId) ?></div></td>
                        <td class="nowrap"><?= h((string)($review['name'] ?? '')) ?></td>
                        <td class="nowrap"><span class="stars"><?= str_repeat('★', $rating) . str_repeat('☆', 5 - $rating) ?></span> <span class="muted"><?= $rating ?></span></td>
                        <td><div class="msg-text"><?= h((string)($review['text'] ?? '')) ?></div></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($review['t'] ?? 0))) ?></td>
                        <td class="nowrap">
                            <form method="post" class="inline" onsubmit="return confirm('删除这条评价？');">
                                <input type="hidden" name="action" value="review_delete"><?= csrf_field() ?>
                                <input type="hidden" name="appId" value="<?= h($appId) ?>">
                                <input type="hidden" name="owner" value="<?= h((string)($review['ownerKey'] ?? '')) ?>">
                                <button class="btn danger small" type="submit">删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    <?php endif; ?>
    <p class="muted small">每个账号对同一应用只保留一条评价，修改时覆盖；删除后该应用评分汇总会立刻变化。</p>
<?php endif; ?>

<?php if ($tab === 'system'): ?>
    <h2>更新发布（只读）</h2>
    <div class="panel">
        <dl class="kv">
            <dt>当前版本</dt><dd><?= h($manifest['version'] !== '' ? $manifest['version'] : '未知') ?></dd>
            <dt>下载地址</dt><dd><code><?= h($manifest['url'] !== '' ? $manifest['url'] : '未发布') ?></code></dd>
            <dt>SHA-256</dt><dd><code><?= h($manifest['sha256'] !== '' ? $manifest['sha256'] : '未发布') ?></code></dd>
            <dt>更新说明</dt><dd style="white-space:pre-wrap"><?= h($manifest['notes']) ?></dd>
        </dl>
        <div class="actions">
            <a class="btn primary" href="../update-server/admin.php" target="_blank" rel="noopener">打开发布后台（上传更新器 / 同步站点）</a>
        </div>
        <p class="muted small">上传更新器、同步 GitHub 站点日志与发布包仍在原来的 <code>/update-server/admin.php</code>，这里不重复实现，避免两套逻辑打架。</p>
    </div>

    <h2>修改管理口令</h2>
    <div class="panel">
        <p class="muted small">与 <code>/update-server/admin.php</code> 共用同一个口令，改完两边都生效。至少 8 位。</p>
        <form method="post">
            <input type="hidden" name="action" value="password"><?= csrf_field() ?>
            <div class="field-row">
                <div class="field"><label for="old">当前口令</label><input id="old" type="password" name="old" autocomplete="current-password" required></div>
                <div class="field"><label for="new">新口令</label><input id="new" type="password" name="new" autocomplete="new-password" minlength="8" required></div>
                <div class="field"><label for="confirm">确认新口令</label><input id="confirm" type="password" name="confirm" autocomplete="new-password" minlength="8" required></div>
            </div>
            <div class="actions"><button class="btn primary" type="submit">保存新口令</button></div>
        </form>
    </div>

    <h2>数据文件</h2>
    <div class="panel">
        <dl class="kv">
            <dt>聊天账号</dt><dd><code>update-server/chat/users.php</code>（<?= count($chatUsers) ?> 个）</dd>
            <dt>聊天消息</dt><dd><code>update-server/chat/messages.php</code>（<?= count($chatMessages) ?> 条）</dd>
            <dt>聊天文件</dt><dd><code>update-server/chat/files.php</code> + <code>chat/files/</code>（<?= $fileStats['count'] ?> 个，14 天自动清理）</dd>
            <dt>应用上传</dt><dd><code>update-server/market/submissions.php</code>（待审 <?= $pendingUploadCount ?> · 更新 <?= $pendingUpdateCount ?> · 已上架 <?= count($approvedApps) ?> · 驳回 <?= count($rejectedApps) ?>）</dd>
            <dt>评分</dt><dd><code>update-server/market/reviews.php</code>（<?= count($reviews) ?> 条）</dd>
            <dt>管理员口令</dt><dd><code>update-server/admin-password.php</code></dd>
        </dl>
    </div>
<?php endif; ?>

</main>
<?php endif; ?>
<footer>极宇训练器服务器后台 · 仅管理员可见 · 数据直接读取 update-server 目录</footer>
</body>
</html>
