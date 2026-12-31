<?php
declare(strict_types=1);

// 极宇训练器 · 服务器管理后台
// 部署位置：站点根 /admin/index.php
// 数据：../update-server（聊天室 chat/、应用市场 market/、管理员口令 admin-password.php）
// 界面：与官网同一套设计语言（青绿主色 / Manrope + Noto Sans SC / 圆角玻璃卡片），
//       所有控件（下拉、折叠、输入框、搜索、口令显示、确认框）均为自绘，不依赖浏览器原生外观。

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

/** 自绘线性图标（24 网格 / 1.8 描边），后台所有图标统一走这里。 */
function ic(string $name, int $size = 16, string $class = ''): string
{
    static $icons = [
        'overview' => '<rect x="3" y="3" width="7" height="7" rx="1.6"/><rect x="14" y="3" width="7" height="7" rx="1.6"/><rect x="3" y="14" width="7" height="7" rx="1.6"/><rect x="14" y="14" width="7" height="7" rx="1.6"/>',
        'package' => '<path d="M21 8.2 12 3 3 8.2v7.6L12 21l9-5.2z"/><path d="M3 8.2 12 13.4l9-5.2"/><path d="M12 13.4V21"/>',
        'users' => '<circle cx="9" cy="8" r="3.2"/><path d="M2.6 20c.6-3.4 3.2-5.2 6.4-5.2s5.8 1.8 6.4 5.2"/><path d="M16.4 5.3a3.2 3.2 0 0 1 0 5.9"/><path d="M18 14.9c2 .6 3.2 2.2 3.5 4.6"/>',
        'message' => '<path d="M21 11.7a8.5 8.5 0 0 1-12.4 7.5L3.5 20.8l1.3-4.7A8.5 8.5 0 1 1 21 11.7z"/>',
        'paperclip' => '<path d="M21.4 11.1l-8.9 8.9a5.2 5.2 0 0 1-7.4-7.4l9.2-9.2a3.5 3.5 0 0 1 5 5l-9.2 9.2a1.8 1.8 0 0 1-2.5-2.5l8.4-8.4"/>',
        'star' => '<path d="M12 3.4l2.6 5.4 5.9.8-4.3 4.2 1 5.9L12 16.9 6.8 19.7l1-5.9L3.5 9.6l5.9-.8z"/>',
        'settings' => '<circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.7 1.7 0 0 0 .3 1.9l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.7 1.7 0 0 0-1.9-.3 1.7 1.7 0 0 0-1 1.5V21a2 2 0 1 1-4 0v-.1a1.7 1.7 0 0 0-1.1-1.5 1.7 1.7 0 0 0-1.9.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.7 1.7 0 0 0 .3-1.9 1.7 1.7 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.7 1.7 0 0 0 1.5-1.1 1.7 1.7 0 0 0-.3-1.9l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.7 1.7 0 0 0 1.9.3H9a1.7 1.7 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.7 1.7 0 0 0 1 1.5 1.7 1.7 0 0 0 1.9-.3l.1-.1a2 2 0 1 1 2.8 2.8l-.1.1a1.7 1.7 0 0 0-.3 1.9V9a1.7 1.7 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.7 1.7 0 0 0-1.5 1z"/>',
        'download' => '<path d="M12 3v12"/><path d="m7 10 5 5 5-5"/><path d="M4 20h16"/>',
        'upload' => '<path d="M12 16V4"/><path d="m7 9 5-5 5 5"/><path d="M4 20h16"/>',
        'refresh' => '<path d="M20 11a8 8 0 0 0-14.6-3.6"/><path d="M4 4v4h4"/><path d="M4 13a8 8 0 0 0 14.6 3.6"/><path d="M20 20v-4h-4"/>',
        'check' => '<path d="m4.5 12.5 5 5 10-11"/>',
        'x' => '<path d="M6 6l12 12M18 6 6 18"/>',
        'trash' => '<path d="M4 7h16"/><path d="M9 7V4.5h6V7"/><path d="M6.5 7l.8 12.5h9.4L17.5 7"/><path d="M10 11v6M14 11v6"/>',
        'logout' => '<path d="M10 4H6a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h4"/><path d="m15 8 4 4-4 4"/><path d="M19 12H9"/>',
        'external' => '<path d="M14 4h6v6"/><path d="M20 4 10 14"/><path d="M18 13v5a2 2 0 0 1-2 2H6a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2h5"/>',
        'search' => '<circle cx="11" cy="11" r="6.5"/><path d="m20 20-4.2-4.2"/>',
        'filter' => '<path d="M3 5h18l-7 8v6l-4 2v-8z"/>',
        'chevron' => '<path d="m6 9 6 6 6-6"/>',
        'eye' => '<path d="M2.5 12S6 5.5 12 5.5 21.5 12 21.5 12 18 18.5 12 18.5 2.5 12 2.5 12z"/><circle cx="12" cy="12" r="3"/>',
        'eye-off' => '<path d="M3 3l18 18"/><path d="M10.6 6.1A9.7 9.7 0 0 1 12 6c6 0 9.5 6 9.5 6a17 17 0 0 1-3 3.7"/><path d="M6.2 7.3A16 16 0 0 0 2.5 12S6 18 12 18a9 9 0 0 0 3.8-.8"/><path d="M9.9 9.9a3 3 0 0 0 4.2 4.2"/>',
        'lock' => '<rect x="4.5" y="10.5" width="15" height="10" rx="2.2"/><path d="M8 10.5V7.5a4 4 0 0 1 8 0v3"/>',
        'sun' => '<circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.93 4.93l1.41 1.41M17.66 17.66l1.41 1.41M2 12h2M20 12h2M6.34 17.66l-1.41 1.41M19.07 4.93l-1.41 1.41"/>',
        'moon' => '<path d="M20.985 12.486a9 9 0 1 1-9.473-9.472c.405-.022.617.46.402.803a6 6 0 0 0 8.268 8.268c.344-.215.825-.004.803.401"/>',
        'alert' => '<path d="M12 3.5 2.8 19.5h18.4z"/><path d="M12 9.5v4.5"/><circle cx="12" cy="17" r=".9" fill="currentColor" stroke="none"/>',
        'info' => '<circle cx="12" cy="12" r="9"/><path d="M12 11v5"/><circle cx="12" cy="8" r=".9" fill="currentColor" stroke="none"/>',
        'inbox' => '<path d="M3 13l3-8h12l3 8"/><path d="M3 13v5a2 2 0 0 0 2 2h14a2 2 0 0 0 2-2v-5"/><path d="M3 13h5l1.5 3h5L16 13h5"/>',
        'arrow-right' => '<path d="M4 12h15"/><path d="m13 6 6 6-6 6"/>',
        'shield' => '<path d="M12 3 5 6v5.5c0 4.2 2.8 7.6 7 9.5 4.2-1.9 7-5.3 7-9.5V6z"/><path d="m9 12 2.1 2.1L15 10.3"/>',
        'folder' => '<path d="M3 7.5a2 2 0 0 1 2-2h4l2 2.5h8a2 2 0 0 1 2 2V18a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/>',
        'image' => '<rect x="3" y="4" width="18" height="16" rx="2.2"/><circle cx="8.5" cy="9.5" r="1.6"/><path d="m21 15-5-5-9 9"/>',
        'megaphone' => '<path d="m3 11 18-5v12L3 13z"/><path d="M11.6 16.8a3 3 0 1 1-5.8-1.6"/>',
        'pin' => '<path d="M12 17v5"/><path d="M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1 1 0 0 0 1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1 1-1 2 2 0 0 0 0-4H8a2 2 0 0 0 0 4 1 1 0 0 1 1 1z"/>',
        'pencil' => '<path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z"/>',
    ];
    $paths = $icons[$name] ?? '';
    $cls = 'ic' . ($class !== '' ? ' ' . $class : '');
    return '<svg class="' . h($cls) . '" width="' . $size . '" height="' . $size . '" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' . $paths . '</svg>';
}

/** 自绘五星评分。 */
function stars(int $rating): string
{
    $out = '<span class="stars" role="img" aria-label="' . $rating . ' 星">';
    for ($i = 1; $i <= 5; ++$i) {
        $on = $i <= $rating;
        $out .= '<svg class="star' . ($on ? ' on' : '') . '" width="13" height="13" viewBox="0 0 24 24" fill="' . ($on ? 'currentColor' : 'none') . '" stroke="currentColor" stroke-width="1.8" stroke-linejoin="round" aria-hidden="true"><path d="M12 3.4l2.6 5.4 5.9.8-4.3 4.2 1 5.9L12 16.9 6.8 19.7l1-5.9L3.5 9.6l5.9-.8z"/></svg>';
    }
    return $out . '</span>';
}

/** 自绘下拉选择（提交时通过隐藏 input 带值）。 */
function dselect(string $name, array $options, string $current, string $ariaLabel = ''): string
{
    $label = (string)($options[$current] ?? reset($options));
    $out = '<div class="dselect" data-name="' . h($name) . '">';
    $out .= '<input type="hidden" name="' . h($name) . '" value="' . h($current) . '">';
    $out .= '<button type="button" class="dselect-btn" aria-haspopup="listbox" aria-expanded="false">'
        . ic('filter', 15) . '<span class="dselect-value">' . h($label) . '</span>' . ic('chevron', 14, 'chev') . '</button>';
    $out .= '<div class="dselect-menu" role="listbox" aria-label="' . h($ariaLabel !== '' ? $ariaLabel : $name) . '">';
    foreach ($options as $value => $text) {
        $selected = (string)$value === $current;
        $out .= '<button type="button" class="dselect-opt' . ($selected ? ' is-selected' : '') . '" role="option" aria-selected="'
            . ($selected ? 'true' : 'false') . '" data-value="' . h((string)$value) . '">' . h($text) . ic('check', 14, 'opt-check') . '</button>';
    }
    return $out . '</div></div>';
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
        case 'notice_save':
            $noticeId = (string)($_POST['id'] ?? '');
            $result = $noticeId !== ''
                ? admin_notice_update($noticeId, (string)($_POST['title'] ?? ''), (string)($_POST['body'] ?? ''),
                    !empty($_POST['pinned']), !empty($_POST['visible']))
                : admin_notice_create((string)($_POST['title'] ?? ''), (string)($_POST['body'] ?? ''),
                    !empty($_POST['pinned']), !empty($_POST['visible']));
            $back = 'notice';
            break;
        case 'notice_flag':
            $result = admin_notice_set_flag((string)($_POST['id'] ?? ''), (string)($_POST['field'] ?? ''),
                (string)($_POST['value'] ?? '') === '1');
            $back = 'notice';
            break;
        case 'notice_delete':
            $result = admin_notice_delete((string)($_POST['id'] ?? ''));
            $back = 'notice';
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
if (!in_array($tab, ['overview', 'notice', 'market', 'users', 'messages', 'files', 'reviews', 'system'], true)) $tab = 'overview';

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
$notices = [];
$editingNotice = null;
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
    $notices = admin_notices();
    if ($tab === 'notice') {
        $editId = trim((string)($_GET['edit'] ?? ''));
        if ($editId !== '') $editingNotice = admin_notice_find($editId);
    }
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

// 导航顺序：概览 → 公告 → 应用审核 → 用户 → 聊天消息 → 聊天文件 → 评分反馈 → 系统
$navItems = [
    'overview' => '概览',
    'notice' => '公告',
    'market' => '应用审核',
    'users' => '用户',
    'messages' => '聊天消息',
    'files' => '聊天文件',
    'reviews' => '评分反馈',
    'system' => '系统',
];
$navIcons = [
    'overview' => 'overview',
    'notice' => 'megaphone',
    'market' => 'package',
    'users' => 'users',
    'messages' => 'message',
    'files' => 'paperclip',
    'reviews' => 'star',
    'system' => 'settings',
];
?>
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="robots" content="noindex,nofollow">
<meta name="color-scheme" content="light dark">
<title>服务器后台 · 极宇训练器</title>
<link rel="stylesheet" href="../assets/fonts/fonts.css?v=5">
<style>
:root{
  color-scheme:light;
  --paper:#f4f7f5;--ink:#142522;--muted:#6a7975;--panel:#e8f0ed;--mint:#a9e4d7;
  --accent:#087d70;--accent-hover:#075e58;--accent-ink:#075e58;--mint-soft:#dff1ec;
  --line:#d3dfdb;--line-strong:#b9cdc8;--star:#d99a1e;
  --danger:#a8412f;--danger-soft:#f8e5e0;--ok:#0b7458;--ok-soft:#dcf2e8;
  --warn-ink:#7a5410;--warn-soft:#fbefd3;
  --glass:rgba(255,255,255,.72);--glass-2:rgba(255,255,255,.9);--glass-strong:rgba(255,255,255,.94);
  --field:rgba(255,255,255,.7);--field-focus:#fff;--hover:rgba(8,125,112,.06);--head-bg:#edf3f1;
  --topbar:rgba(244,247,245,.78);--scrim:rgba(10,32,29,.42);
  --shadow:0 1px 2px rgba(15,60,54,.05),0 12px 30px rgba(15,60,54,.07);
  --shadow-lg:0 24px 60px rgba(15,60,54,.2);
  --ring:0 0 0 3px rgba(8,125,112,.17);
  --display:'Manrope','Noto Sans SC',sans-serif;--mono:'DM Mono',ui-monospace,monospace;
}
html.dark{
  color-scheme:dark;
  --paper:#0d1716;--ink:#e8f4f0;--muted:#99aca7;--panel:#172522;--mint:#a9e4d7;
  --accent:#0f8a7d;--accent-hover:#12a091;--accent-ink:#8de3d1;--mint-soft:#143029;
  --line:#2b3d38;--line-strong:#3a5049;--star:#f2c66d;
  --danger:#f08f82;--danger-soft:#3a1c18;--ok:#7fdcb4;--ok-soft:#11352a;
  --warn-ink:#f2c66d;--warn-soft:#33270e;
  --glass:rgba(23,37,34,.72);--glass-2:rgba(26,44,40,.9);--glass-strong:rgba(24,40,36,.95);
  --field:rgba(13,23,22,.6);--field-focus:#101c1a;--hover:rgba(141,227,209,.07);--head-bg:#1b2b27;
  --topbar:rgba(13,23,22,.76);--scrim:rgba(0,0,0,.58);
  --shadow:0 1px 2px rgba(0,0,0,.35),0 14px 34px rgba(0,0,0,.28);
  --shadow-lg:0 28px 70px rgba(0,0,0,.52);
  --ring:0 0 0 3px rgba(141,227,209,.2);
}
*{box-sizing:border-box}
html,body{margin:0;padding:0}
html{-webkit-text-size-adjust:100%}
body{min-height:100vh;position:relative;background:var(--paper);color:var(--ink);font:14px/1.6 var(--display);-webkit-font-smoothing:antialiased}
body::before{content:"";position:fixed;inset:0;z-index:-2;pointer-events:none;background:
  radial-gradient(900px 540px at 6% -8%,rgba(169,228,215,.6),transparent 62%),
  radial-gradient(720px 460px at 100% -4%,rgba(242,198,109,.16),transparent 60%),
  radial-gradient(900px 640px at 50% 112%,rgba(169,228,215,.34),transparent 62%)}
html.dark body::before{background:
  radial-gradient(900px 540px at 6% -8%,rgba(15,138,125,.26),transparent 62%),
  radial-gradient(720px 460px at 100% -4%,rgba(242,198,109,.06),transparent 60%),
  radial-gradient(900px 640px at 50% 112%,rgba(15,138,125,.16),transparent 62%)}
body::after{content:"";position:fixed;inset:0;z-index:-1;pointer-events:none;opacity:.035;background-image:url("data:image/svg+xml,%3Csvg viewBox='0 0 180 180' xmlns='http://www.w3.org/2000/svg'%3E%3Cfilter id='n'%3E%3CfeTurbulence type='fractalNoise' baseFrequency='.85' numOctaves='3' stitchTiles='stitch'/%3E%3C/filter%3E%3Crect width='100%25' height='100%25' filter='url(%23n)' opacity='.5'/%3E%3C/svg%3E")}
html.dark body::after{opacity:.06}
a{color:var(--accent-ink)}
code{font:12px/1.5 var(--mono);background:var(--field);border:1px solid var(--line);padding:1px 6px;border-radius:6px;word-break:break-all}
.ic{flex:none;display:inline-block;vertical-align:middle}
.muted{color:var(--muted)}
.small{font-size:12px}
h2{font-size:16px;margin:0}
h3{font-size:15px;margin:0}

/* ---------- 顶栏 ---------- */
.topbar{position:sticky;top:0;z-index:30;background:var(--topbar);backdrop-filter:blur(18px) saturate(1.15);-webkit-backdrop-filter:blur(18px) saturate(1.15);border-bottom:1px solid var(--line)}
.topbar-inner{max-width:1220px;margin:0 auto;padding:12px 26px;display:flex;align-items:center;gap:14px;flex-wrap:wrap}
.brand{display:flex;align-items:center;gap:10px;text-decoration:none;color:var(--ink);flex:none}
.brand img{width:34px;height:34px;border-radius:10px;display:block}
.brand strong{display:block;font-size:14px;font-weight:800;letter-spacing:-.01em;line-height:1.25}
.brand small{display:block;font:10px/1.4 var(--mono);letter-spacing:.08em;color:var(--muted);text-transform:uppercase}
.tabs{display:flex;align-items:center;gap:2px;padding:4px;border-radius:999px;background:var(--panel);border:1px solid var(--line);flex:1 1 auto;flex-wrap:wrap;min-width:0}
.tabs a{display:inline-flex;align-items:center;gap:6px;padding:7px 12px;border-radius:999px;color:var(--muted);text-decoration:none;font-size:13px;font-weight:700;white-space:nowrap;transition:background .18s,color .18s}
.tabs a:hover{color:var(--ink);background:var(--hover)}
.tabs a.active{background:var(--accent);color:#fff;box-shadow:0 8px 18px rgba(8,125,112,.26)}
html.dark .tabs a.active{color:#eaf8f3;box-shadow:0 8px 18px rgba(0,0,0,.28)}
.tabs a .ic{opacity:.88}
.badge{display:inline-flex;align-items:center;justify-content:center;min-width:18px;height:18px;padding:0 5px;border-radius:999px;background:var(--warn-soft);color:var(--warn-ink);font:700 11px/1 var(--display)}
.tabs a.active .badge{background:rgba(255,255,255,.24);color:#fff}
.top-actions{display:flex;align-items:center;gap:12px;white-space:nowrap;margin-left:auto}
.top-link{display:inline-flex;align-items:center;gap:4px;color:var(--muted);text-decoration:none;font-size:12px;font-weight:600}
.top-link:hover{color:var(--accent-ink)}
.icon-btn{display:grid;place-items:center;width:34px;height:34px;border-radius:50%;border:1px solid var(--line);background:transparent;color:var(--accent-ink);cursor:pointer;transition:border-color .18s,background .18s}
.icon-btn:hover{border-color:var(--accent);background:var(--hover)}
.icon-btn:focus-visible{outline:none;box-shadow:var(--ring)}
.theme-toggle .ic-sun{display:none}
html.dark .theme-toggle .ic-sun{display:block}
html.dark .theme-toggle .ic-moon{display:none}

/* ---------- 页面 ---------- */
.page{max-width:1220px;margin:0 auto;padding:22px 26px 10px}
.section-head{display:flex;align-items:center;gap:8px;margin:26px 0 12px}
.section-head:first-child{margin-top:0}
.section-head h2{font-size:16px;font-weight:800;letter-spacing:-.02em}
.section-head .count{display:inline-flex;align-items:center;justify-content:center;min-width:22px;height:22px;padding:0 7px;border-radius:999px;background:var(--mint-soft);color:var(--accent-ink);font:700 11px/1 var(--display)}
.section-head .spacer{flex:1}
.section-head .hint{color:var(--muted);font-size:12px}
footer{max-width:1220px;margin:0 auto;padding:10px 26px 28px;color:var(--muted);font-size:11px;display:flex;justify-content:space-between;gap:12px;flex-wrap:wrap}

/* ---------- 按钮 ---------- */
.btn{display:inline-flex;align-items:center;justify-content:center;gap:7px;height:38px;padding:0 16px;border-radius:10px;border:1px solid var(--line);background:var(--glass-2);color:var(--ink);font:700 13px/1 var(--display);text-decoration:none;cursor:pointer;white-space:nowrap;transition:background .18s,border-color .18s,color .18s,box-shadow .18s,transform .12s;user-select:none}
.btn:hover{border-color:var(--accent);color:var(--accent-ink)}
.btn:active{transform:translateY(1px)}
.btn:focus-visible{outline:none;box-shadow:var(--ring)}
.btn.primary{background:var(--accent);border-color:var(--accent);color:#fff;box-shadow:0 8px 20px rgba(8,125,112,.24)}
.btn.primary:hover{background:var(--accent-hover);border-color:var(--accent-hover);color:#fff}
html.dark .btn.primary,html.dark .btn.primary:hover{color:#eaf8f3}
.btn.danger{background:var(--danger-soft);border-color:transparent;color:var(--danger)}
.btn.danger:hover{border-color:var(--danger);color:var(--danger)}
.btn.danger-solid{background:#b4453b;border-color:#b4453b;color:#fff}
.btn.danger-solid:hover{filter:brightness(1.08);color:#fff}
.btn.small{height:30px;padding:0 11px;border-radius:8px;font-size:12px;gap:5px}
.btn.block{width:100%;height:44px;border-radius:12px;font-size:14px}
form.inline{display:inline-flex;gap:8px;align-items:center;flex-wrap:wrap;margin:0}
.actions{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-top:14px}

/* ---------- 状态胶囊 / 提示 ---------- */
.pill{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:999px;font:700 11px/1.4 var(--display);white-space:nowrap}
.pill.warn{background:var(--warn-soft);color:var(--warn-ink)}
.pill.ok{background:var(--ok-soft);color:var(--ok)}
.pill.err{background:var(--danger-soft);color:var(--danger)}
.pill.info{background:var(--mint-soft);color:var(--accent-ink)}
.pill.off{background:var(--panel);color:var(--muted)}
.pill .dot{width:6px;height:6px;border-radius:50%;background:currentColor;display:inline-block}
.notice{display:flex;align-items:flex-start;gap:10px;padding:12px 14px;border-radius:14px;margin-bottom:16px;font-weight:600;font-size:13px;border:1px solid transparent;word-break:break-word}
.notice .ic{margin-top:2px}
.notice.ok{background:var(--ok-soft);color:var(--ok)}
.notice.error{background:var(--danger-soft);color:var(--danger)}

/* ---------- 表单控件（全部自绘外观） ---------- */
.input{appearance:none;-webkit-appearance:none;height:40px;padding:0 12px;border-radius:10px;border:1px solid var(--line);background:var(--field);color:var(--ink);font:14px/1.4 var(--display);outline:none;transition:border-color .18s,box-shadow .18s,background .18s;min-width:0}
.input::placeholder{color:var(--muted);opacity:.72}
.input:hover{border-color:var(--line-strong)}
.input:focus{border-color:var(--accent);box-shadow:var(--ring);background:var(--field-focus)}
.input:-webkit-autofill{-webkit-box-shadow:0 0 0 40px var(--field-focus) inset;-webkit-text-fill-color:var(--ink)}
input[type=search]::-webkit-search-cancel-button,input[type=search]::-webkit-search-decoration{-webkit-appearance:none;display:none}
.search{position:relative;display:flex;align-items:center;flex:1 1 260px;max-width:380px;min-width:220px}
.search-ico{position:absolute;left:12px;color:var(--muted);pointer-events:none}
.search-input{width:100%;padding-left:36px;padding-right:36px}
.search-clear{position:absolute;right:7px;width:26px;height:26px;display:grid;place-items:center;border:none;border-radius:50%;background:transparent;color:var(--muted);cursor:pointer}
.search-clear:hover{background:var(--hover);color:var(--ink)}
.search-clear[hidden]{display:none}
.pw{position:relative;display:block}
.pw .input{width:100%;padding-left:38px;padding-right:42px}
.pw-lead{position:absolute;left:12px;top:50%;transform:translateY(-50%);color:var(--muted);pointer-events:none}
.pw-toggle{position:absolute;right:6px;top:50%;transform:translateY(-50%);width:28px;height:28px;display:grid;place-items:center;border:none;border-radius:8px;background:transparent;color:var(--muted);cursor:pointer}
.pw-toggle:hover{background:var(--hover);color:var(--ink)}
.pw-toggle .ic-off{display:none}
.pw-toggle.on .ic-on{display:none}
.pw-toggle.on .ic-off{display:block}
.note-input{min-width:240px;flex:1 1 240px}
textarea.input{height:auto;min-height:132px;padding:10px 12px;line-height:1.7;resize:vertical;width:100%}
.form-stack{display:flex;flex-direction:column;gap:14px}
.switch-row{display:flex;gap:22px;flex-wrap:wrap;align-items:center}
.switch{position:relative;display:inline-flex;align-items:center;gap:9px;cursor:pointer;user-select:none;font-size:13px;font-weight:700;color:var(--ink)}
.switch input{position:absolute;width:1px;height:1px;opacity:0;pointer-events:none}
.switch-track{position:relative;width:40px;height:24px;border-radius:999px;background:var(--line-strong);border:1px solid var(--line);transition:background .18s,border-color .18s;flex:none}
.switch-thumb{position:absolute;top:2px;left:2px;width:18px;height:18px;border-radius:50%;background:#fff;box-shadow:0 1px 3px rgba(0,0,0,.25);transition:transform .18s}
.switch input:checked + .switch-track{background:var(--accent);border-color:var(--accent)}
.switch input:checked + .switch-track .switch-thumb{transform:translateX(16px)}
.switch input:focus-visible + .switch-track{box-shadow:var(--ring)}
html.dark .switch-thumb{background:#eaf4f1}
.field-row{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:12px}
.field-label{display:block;font-size:12px;font-weight:700;color:var(--muted);margin:0 0 6px}

/* ---------- 自绘下拉 ---------- */
.dselect{position:relative;flex:none}
.dselect-btn{display:inline-flex;align-items:center;gap:7px;height:40px;min-width:124px;padding:0 12px;border-radius:10px;border:1px solid var(--line);background:var(--field);color:var(--ink);font:700 13px/1 var(--display);cursor:pointer;transition:border-color .18s,box-shadow .18s,background .18s}
.dselect-btn:hover{border-color:var(--line-strong)}
.dselect-btn:focus-visible{outline:none;border-color:var(--accent);box-shadow:var(--ring)}
.dselect-btn>.ic:first-child{color:var(--muted)}
.dselect-btn .chev{margin-left:auto;color:var(--muted);transition:transform .2s}
.dselect.open .dselect-btn{border-color:var(--accent);box-shadow:var(--ring);background:var(--field-focus)}
.dselect.open .dselect-btn .chev{transform:rotate(180deg)}
.dselect-value{white-space:nowrap}
.dselect-menu{position:absolute;left:0;top:calc(100% + 6px);min-width:100%;padding:6px;border-radius:12px;border:1px solid var(--line);background:var(--glass-2);box-shadow:var(--shadow-lg);backdrop-filter:blur(18px);-webkit-backdrop-filter:blur(18px);z-index:40;display:none;flex-direction:column;gap:2px}
.dselect.open .dselect-menu{display:flex;animation:pop .14s ease}
.dselect-opt{display:flex;align-items:center;gap:8px;width:100%;padding:8px 10px;border:none;border-radius:8px;background:transparent;color:var(--ink);font:600 13px/1.4 var(--display);text-align:left;cursor:pointer;white-space:nowrap}
.dselect-opt:hover,.dselect-opt:focus-visible{background:var(--hover);outline:none}
.dselect-opt .opt-check{margin-left:auto;color:var(--accent-ink);opacity:0}
.dselect-opt.is-selected{color:var(--accent-ink)}
.dselect-opt.is-selected .opt-check{opacity:1}
@keyframes pop{from{opacity:0;transform:translateY(-4px)}to{opacity:1;transform:none}}

/* ---------- 自绘折叠 ---------- */
.fold{margin-top:10px}
.fold-btn{display:inline-flex;align-items:center;gap:5px;border:none;background:transparent;color:var(--accent-ink);font:700 12px/1.4 var(--display);cursor:pointer;padding:4px 0}
.fold-btn .chev{transition:transform .2s}
.fold-btn[aria-expanded=true] .chev{transform:rotate(180deg)}
.fold-btn:hover{text-decoration:underline;text-underline-offset:3px}
.fold-btn:focus-visible{outline:none;box-shadow:var(--ring);border-radius:6px}
.fold-body{margin-top:6px}
.fold-body[hidden]{display:none}

/* ---------- 卡片 / 面板 ---------- */
.panel,.card{background:var(--glass);border:1px solid var(--line);border-radius:16px;box-shadow:var(--shadow);margin-bottom:12px;backdrop-filter:blur(10px);-webkit-backdrop-filter:blur(10px)}
.panel{padding:16px 18px}
.card{padding:16px 18px}
.card-head{display:flex;align-items:center;gap:10px;flex-wrap:wrap;margin-bottom:8px}
.card-head .spacer{flex:1}
.card-ico{width:38px;height:38px;border-radius:11px;display:grid;place-items:center;background:var(--mint-soft);color:var(--accent-ink);flex:none}
.card-ico.warn{background:var(--warn-soft);color:var(--warn-ink)}
.card-ico.err{background:var(--danger-soft);color:var(--danger)}
.card-title{font-size:15px;font-weight:800;letter-spacing:-.01em}
.meta{display:flex;gap:6px 16px;flex-wrap:wrap;color:var(--muted);font-size:12px}
.meta b{color:var(--ink);font-weight:700}
.summary{margin:10px 0 0;font-weight:600;color:var(--ink)}
pre.desc{margin:8px 0 0;padding:10px 12px;border-radius:10px;background:var(--field);border:1px solid var(--line);white-space:pre-wrap;word-break:break-word;font:12px/1.65 var(--mono);color:var(--ink)}
.diff{display:grid;grid-template-columns:88px 1fr;gap:6px 12px;font-size:12px;margin:10px 0 0;padding:10px 12px;border-radius:10px;background:var(--field);border:1px solid var(--line)}
.diff dt{color:var(--muted)}
.diff dd{margin:0;word-break:break-word}
.diff .old{color:var(--muted);text-decoration:line-through}
.diff .new{color:var(--accent-ink);font-weight:700}
.empty{display:flex;flex-direction:column;align-items:center;gap:6px;padding:28px 20px;text-align:center;color:var(--muted);font-size:13px;background:var(--glass);border:1px dashed var(--line-strong);border-radius:16px;margin-bottom:12px}
.empty .ic{opacity:.55}

/* ---------- 概览 ---------- */
.stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(148px,1fr));gap:12px;margin-bottom:16px}
.stat{background:var(--glass);border:1px solid var(--line);border-radius:16px;padding:14px 15px;box-shadow:var(--shadow);backdrop-filter:blur(10px);-webkit-backdrop-filter:blur(10px)}
.stat .label{display:flex;align-items:center;gap:6px;font-size:12px;color:var(--muted)}
.stat .label .ic{color:var(--accent-ink);opacity:.85}
.stat .value{font:800 28px/1.15 var(--display);letter-spacing:-.04em;font-variant-numeric:tabular-nums;margin-top:6px}
.stat .sub{font-size:12px;color:var(--muted);margin-top:3px}
.stat .sub a{color:var(--accent-ink);text-decoration:none;font-weight:700}
.stat .sub a:hover{text-decoration:underline;text-underline-offset:3px}
.kv{display:grid;grid-template-columns:130px 1fr;gap:8px 16px;font-size:13px;margin:0}
.kv dt{color:var(--muted)}
.kv dd{margin:0;word-break:break-all}

/* ---------- 表格 ---------- */
.table-wrap{background:var(--glass);border:1px solid var(--line);border-radius:16px;box-shadow:var(--shadow);overflow:hidden;margin-bottom:12px;backdrop-filter:blur(10px);-webkit-backdrop-filter:blur(10px)}
.table-scroll{overflow-x:auto}
table{width:100%;border-collapse:collapse;font-size:13px}
thead th{background:var(--head-bg);color:var(--muted);font-size:11px;font-weight:700;letter-spacing:.04em;padding:11px 14px;text-align:left;white-space:nowrap;border-bottom:1px solid var(--line)}
tbody td{padding:12px 14px;vertical-align:top;border-bottom:1px solid var(--line)}
tbody tr:last-child td{border-bottom:none}
tbody tr{transition:background .15s}
tbody tr:hover{background:var(--hover)}
td.num,th.num{text-align:right;white-space:nowrap;font-variant-numeric:tabular-nums}
td.num{font-family:var(--mono);font-size:12px}
td.nowrap,th.nowrap{white-space:nowrap}
.msg-text{white-space:pre-wrap;word-break:break-word;max-width:560px}
.notice-body{white-space:pre-wrap;word-break:break-word;font-size:13px;line-height:1.75;color:var(--ink);margin-top:2px}
.attach{display:inline-flex;align-items:center;gap:6px;margin-top:4px;padding:3px 9px;border-radius:8px;background:var(--mint-soft);color:var(--accent-ink);font-size:12px;font-weight:600}
.stars{display:inline-flex;align-items:center;gap:2px;color:var(--muted);vertical-align:middle}
.stars .star{color:var(--line-strong);opacity:.9}
.stars .star.on{color:var(--star);opacity:1}

/* ---------- 工具栏 ---------- */
.toolbar{display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin-bottom:12px}
.filter-form{display:flex;gap:8px;align-items:center;flex-wrap:wrap;flex:1}
.toolbar .spacer{flex:1}

/* ---------- 登录页 ---------- */
.login-wrap{min-height:100vh;display:flex;align-items:center;justify-content:center;padding:28px 18px}
.login-card{width:100%;max-width:400px;background:var(--glass);border:1px solid var(--line);border-radius:24px;padding:30px 28px 24px;box-shadow:var(--shadow-lg);backdrop-filter:blur(22px);-webkit-backdrop-filter:blur(22px)}
.login-brand{display:flex;align-items:center;gap:12px;margin-bottom:22px}
.login-brand img{width:44px;height:44px;border-radius:12px;display:block}
.login-brand strong{display:block;font-size:15px;font-weight:800;letter-spacing:-.01em;line-height:1.3}
.login-brand small{display:block;font:10px/1.4 var(--mono);letter-spacing:.08em;color:var(--muted);text-transform:uppercase}
.login-card h1{font-size:24px;font-weight:800;letter-spacing:-.04em;margin:0 0 4px;line-height:1.2}
.login-sub{margin:0 0 18px;color:var(--muted);font-size:13px}
.login-form .btn{margin-top:18px}
.login-note{margin:16px 0 0;font-size:11px;color:var(--muted);line-height:1.8}
.login-note code{border:none;background:transparent;padding:0;font-size:11px;color:var(--muted)}
.login-top{position:fixed;top:16px;right:18px}

/* ---------- 自绘确认框 ---------- */
.modal{position:fixed;inset:0;z-index:80;display:grid;place-items:center;padding:20px}
.modal[hidden]{display:none}
.modal-mask{position:absolute;inset:0;background:var(--scrim);backdrop-filter:blur(4px);-webkit-backdrop-filter:blur(4px)}
.modal-card{position:relative;width:100%;max-width:400px;background:var(--glass-strong);border:1px solid var(--line);border-radius:22px;padding:24px 24px 20px;box-shadow:var(--shadow-lg);backdrop-filter:blur(24px);-webkit-backdrop-filter:blur(24px);animation:pop .16s ease}
.modal-ico{width:42px;height:42px;border-radius:13px;display:grid;place-items:center;background:var(--danger-soft);color:var(--danger);margin-bottom:14px}
.modal-card h3{margin:0 0 6px;font-size:18px;font-weight:800;letter-spacing:-.02em}
.modal-card p{margin:0;color:var(--muted);font-size:13px;line-height:1.7;word-break:break-word}
.modal-actions{display:flex;justify-content:flex-end;gap:8px;margin-top:22px}

@media (max-width:820px){
  .topbar-inner{padding:10px 14px;gap:10px}
  .tabs{order:3;width:100%;border-radius:16px}
  .page{padding:16px 14px 6px}
  footer{padding:10px 14px 24px}
  .kv{grid-template-columns:1fr}
  .field-row{grid-template-columns:1fr}
}
@media (max-width:560px){
  .tabs a{padding:7px 10px;font-size:12px}
  .top-actions{gap:8px}
  .top-link{display:none}
}
</style>
</head>
<body>
<?php if (!$logged): ?>
<div class="login-top">
    <button class="icon-btn theme-toggle" type="button" data-theme-toggle aria-label="切换深色模式"><?= ic('moon', 16, 'ic-moon') ?><?= ic('sun', 16, 'ic-sun') ?></button>
</div>
<div class="login-wrap">
    <div class="login-card">
        <div class="login-brand">
            <img src="../assets/story/trainer.png" width="44" height="44" alt="">
            <div><strong>极宇训练器</strong><small>Server Console</small></div>
        </div>
        <h1>登录后台</h1>
        <p class="login-sub">公告 · 聊天室 · 应用市场 · 评分反馈 · 用户管理</p>
        <?php if ($flashMessage): ?>
            <div class="notice <?= $flashMessage['ok'] ? 'ok' : 'error' ?>"><?= ic($flashMessage['ok'] ? 'check' : 'alert', 16) ?><span><?= h($flashMessage['text']) ?></span></div>
        <?php endif; ?>
        <form method="post" class="login-form">
            <input type="hidden" name="action" value="login">
            <?= csrf_field() ?>
            <label class="field-label" for="password">管理员口令</label>
            <div class="pw">
                <?= ic('lock', 16, 'pw-lead') ?>
                <input id="password" class="input" name="password" type="password" autocomplete="current-password" placeholder="输入管理口令" autofocus required>
                <button type="button" class="pw-toggle" aria-label="显示口令"><?= ic('eye', 16, 'ic-on') ?><?= ic('eye-off', 16, 'ic-off') ?></button>
            </div>
            <button class="btn primary block" type="submit">进入后台<?= ic('arrow-right', 16) ?></button>
        </form>
        <p class="login-note">与 <code>/update-server/admin.php</code> 共用同一口令（<code>update-server/admin-password.php</code>）。</p>
    </div>
</div>
<?php else: ?>
<header class="topbar">
    <div class="topbar-inner">
        <a class="brand" href="?tab=overview">
            <img src="../assets/story/trainer.png" width="34" height="34" alt="">
            <span><strong>极宇训练器</strong><small>Server Console</small></span>
        </a>
        <nav class="tabs" aria-label="后台导航">
            <?php foreach ($navItems as $key => $label): ?>
                <?php $count = $key === 'market' ? ($pendingUploadCount + $pendingUpdateCount) : 0; ?>
                <a href="?tab=<?= h($key) ?>" class="<?= $tab === $key ? 'active' : '' ?>"><?= ic($navIcons[$key] ?? 'overview', 15) ?><?= h($label) ?><?php if ($count > 0): ?><span class="badge"><?= $count ?></span><?php endif; ?></a>
            <?php endforeach; ?>
        </nav>
        <div class="top-actions">
            <button class="icon-btn theme-toggle" type="button" data-theme-toggle aria-label="切换深色模式"><?= ic('moon', 16, 'ic-moon') ?><?= ic('sun', 16, 'ic-sun') ?></button>
            <a class="top-link" href="../update-server/admin.php" target="_blank" rel="noopener"><?= ic('external', 13) ?>发布后台</a>
            <a class="top-link" href="../" target="_blank" rel="noopener"><?= ic('external', 13) ?>官网</a>
            <form method="post" class="inline"><input type="hidden" name="action" value="logout"><?= csrf_field() ?><button class="btn small" type="submit"><?= ic('logout', 14) ?>退出</button></form>
        </div>
    </div>
</header>
<main class="page">
<?php if ($flashMessage): ?>
    <div class="notice <?= $flashMessage['ok'] ? 'ok' : 'error' ?>"><?= ic($flashMessage['ok'] ? 'check' : 'alert', 16) ?><span><?= h($flashMessage['text']) ?></span></div>
<?php endif; ?>

<?php if ($tab === 'overview'): ?>
    <div class="stats">
        <div class="stat"><div class="label"><?= ic('upload', 14) ?>待审上传</div><div class="value"><?= $pendingUploadCount ?></div><div class="sub"><a href="?tab=market">去审核 →</a></div></div>
        <div class="stat"><div class="label"><?= ic('refresh', 14) ?>待审更新</div><div class="value"><?= $pendingUpdateCount ?></div><div class="sub"><a href="?tab=market">去审核 →</a></div></div>
        <div class="stat"><div class="label"><?= ic('package', 14) ?>已上架</div><div class="value"><?= count($approvedApps) ?></div><div class="sub">账号上传 · 官方 <?= count($officialApps) ?></div></div>
        <div class="stat"><div class="label"><?= ic('users', 14) ?>注册用户</div><div class="value"><?= count($chatUsers) ?></div><div class="sub">当前在线 <?= count($chatOnline) ?></div></div>
        <div class="stat"><div class="label"><?= ic('message', 14) ?>聊天消息</div><div class="value"><?= count($chatMessages) ?></div><div class="sub"><a href="?tab=messages">查看 →</a></div></div>
        <div class="stat"><div class="label"><?= ic('paperclip', 14) ?>聊天文件（14 天）</div><div class="value"><?= $fileStats['count'] ?></div><div class="sub"><?= h(admin_fmt_size($fileStats['bytes'])) ?></div></div>
        <div class="stat"><div class="label"><?= ic('star', 14) ?>评分评价</div><div class="value"><?= count($reviews) ?></div><div class="sub"><a href="?tab=reviews">查看 →</a></div></div>
    </div>
    <div class="panel">
        <?php if ($pendingUploadCount + $pendingUpdateCount === 0): ?>
            <div class="muted">没有待审核的应用或更新。</div>
        <?php else: ?>
            <div class="muted">有 <?= $pendingUploadCount ?> 个上传、<?= $pendingUpdateCount ?> 个更新等待审核。</div>
            <div class="actions"><a class="btn primary" href="?tab=market"><?= ic('shield', 15) ?>前往应用审核</a></div>
        <?php endif; ?>
    </div>
    <div class="panel">
        <dl class="kv">
            <dt>当前更新器版本</dt><dd><?= h($manifest['version'] !== '' ? $manifest['version'] : '未知') ?></dd>
            <dt>发布 / 同步</dt><dd><a href="../update-server/admin.php" target="_blank" rel="noopener">打开发布后台</a>（上传更新器、同步站点与发布包）</dd>
            <dt>数据目录</dt><dd><code>update-server/chat</code> · <code>update-server/market</code></dd>
        </dl>
    </div>
<?php endif; ?>

<?php if ($tab === 'notice'): ?>
    <?php $isEdit = $editingNotice !== null; ?>
    <div class="section-head"><h2><?= $isEdit ? '修改公告' : '发布公告' ?></h2><?php if ($isEdit): ?><span class="hint">正在编辑：<?= h((string)$editingNotice['title']) ?></span><?php endif; ?></div>
    <div class="panel">
        <form method="post" class="form-stack">
            <input type="hidden" name="action" value="notice_save"><?= csrf_field() ?>
            <?php if ($isEdit): ?><input type="hidden" name="id" value="<?= h((string)$editingNotice['id']) ?>"><?php endif; ?>
            <div>
                <label class="field-label" for="notice-title">标题</label>
                <input id="notice-title" class="input" name="title" maxlength="<?= NOTICE_TITLE_MAX ?>" required placeholder="公告标题（最多 <?= NOTICE_TITLE_MAX ?> 字）" value="<?= h($isEdit ? (string)$editingNotice['title'] : '') ?>" style="width:100%">
            </div>
            <div>
                <label class="field-label" for="notice-body">正文</label>
                <textarea id="notice-body" class="input" name="body" maxlength="<?= NOTICE_BODY_MAX ?>" rows="5" required placeholder="公告内容（保留换行，最多 <?= NOTICE_BODY_MAX ?> 字）"><?= h($isEdit ? (string)$editingNotice['body'] : '') ?></textarea>
            </div>
            <div class="switch-row">
                <label class="switch"><input type="checkbox" name="pinned" value="1"<?= ($isEdit && !empty($editingNotice['pinned'])) ? ' checked' : '' ?>><span class="switch-track"><span class="switch-thumb"></span></span><?= ic('pin', 13) ?>置顶显示</label>
                <label class="switch"><input type="checkbox" name="visible" value="1"<?= (!$isEdit || !empty($editingNotice['visible'])) ? ' checked' : '' ?>><span class="switch-track"><span class="switch-thumb"></span></span><?= ic('eye', 13) ?>客户端可见</label>
            </div>
            <div class="actions" style="margin-top:0">
                <button class="btn primary" type="submit"><?= ic($isEdit ? 'check' : 'upload', 15) ?><?= $isEdit ? '保存修改' : '发布公告' ?></button>
                <?php if ($isEdit): ?><a class="btn" href="?tab=notice">取消编辑</a><?php endif; ?>
            </div>
        </form>
    </div>

    <div class="section-head"><h2>已发布公告</h2><span class="count"><?= count($notices) ?></span><span class="hint">置顶优先，其余按发布时间倒序</span></div>
    <?php if (!$notices): ?>
        <div class="empty"><?= ic('megaphone', 26) ?><span>还没有公告，发布第一条吧。</span></div>
    <?php else: ?>
        <?php foreach ($notices as $row): ?>
            <?php $nid = (string)$row['id']; ?>
            <article class="card">
                <div class="card-head">
                    <span class="card-ico"><?= ic('megaphone', 19) ?></span>
                    <h3 class="card-title"><?= h((string)$row['title']) ?></h3>
                    <?php if (!empty($row['pinned'])): ?><span class="pill info"><?= ic('pin', 12) ?>置顶</span><?php endif; ?>
                    <?php if (empty($row['visible'])): ?><span class="pill off"><?= ic('eye-off', 12) ?>已隐藏</span><?php endif; ?>
                    <span class="spacer"></span>
                    <span class="muted small"><?= h($nid) ?> · 发布于 <?= h(admin_fmt_time((int)$row['t'])) ?><?= ((int)$row['u'] > (int)$row['t']) ? ' · 修改于 ' . h(admin_fmt_time((int)$row['u'])) : '' ?></span>
                </div>
                <div class="notice-body"><?= h((string)$row['body']) ?></div>
                <div class="actions">
                    <a class="btn small" href="?tab=notice&amp;edit=<?= h($nid) ?>"><?= ic('pencil', 13) ?>编辑</a>
                    <form method="post" class="inline">
                        <input type="hidden" name="action" value="notice_flag"><?= csrf_field() ?>
                        <input type="hidden" name="id" value="<?= h($nid) ?>">
                        <input type="hidden" name="field" value="pinned">
                        <input type="hidden" name="value" value="<?= empty($row['pinned']) ? '1' : '0' ?>">
                        <button class="btn small" type="submit"><?= ic('pin', 13) ?><?= !empty($row['pinned']) ? '取消置顶' : '置顶' ?></button>
                    </form>
                    <form method="post" class="inline">
                        <input type="hidden" name="action" value="notice_flag"><?= csrf_field() ?>
                        <input type="hidden" name="id" value="<?= h($nid) ?>">
                        <input type="hidden" name="field" value="visible">
                        <input type="hidden" name="value" value="<?= !empty($row['visible']) ? '0' : '1' ?>">
                        <button class="btn small" type="submit"><?= ic(!empty($row['visible']) ? 'eye-off' : 'eye', 13) ?><?= !empty($row['visible']) ? '隐藏' : '显示' ?></button>
                    </form>
                    <form method="post" class="inline" data-confirm="确定删除公告「<?= h((string)$row['title']) ?>」吗？不可恢复。">
                        <input type="hidden" name="action" value="notice_delete"><?= csrf_field() ?>
                        <input type="hidden" name="id" value="<?= h($nid) ?>">
                        <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                    </form>
                </div>
            </article>
        <?php endforeach; ?>
    <?php endif; ?>
    <p class="muted small">公告由训练器「公告栏」页经加密接口 <code>/update-server/notice.php</code> 拉取；隐藏后客户端不再展示，可同时发布多条（最多 <?= NOTICE_MAX_COUNT ?> 条）。</p>
<?php endif; ?>

<?php if ($tab === 'market'): ?>
    <div class="section-head"><h2>待审上传</h2><span class="count"><?= count($pendingUploads) ?></span></div>
    <?php if (!$pendingUploads): ?>
        <div class="empty"><?= ic('inbox', 26) ?><span>没有待审上传。</span></div>
    <?php endif; ?>
    <?php foreach ($pendingUploads as $row): ?>
        <?php $id = (string)($row['id'] ?? ''); $name = (string)($row['name'] ?? ''); $foldId = 'fold-up-' . $id; ?>
        <article class="card">
            <div class="card-head">
                <span class="card-ico warn"><?= ic('package', 19) ?></span>
                <h3 class="card-title"><?= h($name) ?></h3>
                <span class="pill warn">待审上传</span>
                <span class="spacer"></span>
                <span class="muted small"><?= h($id) ?> · <?= h(admin_fmt_time((int)($row['created'] ?? 0))) ?></span>
            </div>
            <div class="meta">
                <span>版本 <b>v<?= h((string)($row['version'] ?? '')) ?></b></span>
                <span>上传者 <b><?= h((string)($row['owner'] ?? '')) ?></b></span>
                <span>大小 <b><?= h(admin_fmt_size((int)($row['size'] ?? 0))) ?></b></span>
                <span>启动程序 <code><?= h((string)($row['exe'] ?? '') !== '' ? (string)$row['exe'] : '未指定') ?></code></span>
            </div>
            <p class="summary"><?= h((string)($row['summary'] ?? '')) ?></p>
            <?php if ((string)($row['desc'] ?? '') !== ''): ?>
                <pre class="desc"><?= h((string)$row['desc']) ?></pre>
            <?php endif; ?>
            <div class="fold">
                <button type="button" class="fold-btn" aria-expanded="false" data-fold="<?= h($foldId) ?>"><?= ic('chevron', 14, 'chev') ?>SHA-256 与文件</button>
                <div class="fold-body" id="<?= h($foldId) ?>" hidden>
                    <pre class="desc">SHA-256: <?= h((string)($row['sha256'] ?? '')) ?>
文件: <?= h((string)($row['file'] ?? '')) ?></pre>
                </div>
            </div>
            <div class="actions">
                <a class="btn" href="?download=pending&amp;id=<?= h($id) ?>"><?= ic('download', 15) ?>下载 ZIP 核对</a>
                <form method="post" class="inline">
                    <input type="hidden" name="action" value="app_approve"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <button class="btn primary" type="submit"><?= ic('check', 15) ?>通过并上架</button>
                </form>
                <form method="post" class="inline" data-confirm="确定驳回这个上传吗？">
                    <input type="hidden" name="action" value="app_reject"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <input type="text" name="note" class="input note-input" maxlength="200" placeholder="驳回原因（会显示在上传者那里）">
                    <button class="btn danger" type="submit"><?= ic('x', 15) ?>驳回</button>
                </form>
            </div>
        </article>
    <?php endforeach; ?>

    <div class="section-head"><h2>待审更新</h2><span class="count"><?= count($pendingUpdates) ?></span></div>
    <?php if (!$pendingUpdates): ?>
        <div class="empty"><?= ic('inbox', 26) ?><span>没有待审更新。</span></div>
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
        <article class="card">
            <div class="card-head">
                <span class="card-ico"><?= ic('refresh', 19) ?></span>
                <h3 class="card-title"><?= h((string)($row['name'] ?? '')) ?></h3>
                <span class="pill warn">待审更新</span>
                <span class="spacer"></span>
                <span class="muted small"><?= h($id) ?> · 提交于 <?= h(admin_fmt_time((int)($up['created'] ?? 0))) ?></span>
            </div>
            <div class="meta">
                <span>版本 <b>v<?= h((string)($row['version'] ?? '')) ?> → v<?= h((string)($up['version'] ?? '')) ?></b></span>
                <span>上传者 <b><?= h((string)($row['owner'] ?? '')) ?></b></span>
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
                    <a class="btn" href="?download=update&amp;id=<?= h($id) ?>"><?= ic('download', 15) ?>下载新 ZIP 核对</a>
                <?php endif; ?>
                <form method="post" class="inline">
                    <input type="hidden" name="action" value="app_approve"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <button class="btn primary" type="submit"><?= ic('check', 15) ?>通过更新</button>
                </form>
                <form method="post" class="inline" data-confirm="确定驳回这次更新吗？旧版本会继续在线。">
                    <input type="hidden" name="action" value="app_reject"><?= csrf_field() ?>
                    <input type="hidden" name="id" value="<?= h($id) ?>">
                    <input type="text" name="note" class="input note-input" maxlength="200" placeholder="驳回原因（会显示在上传者那里）">
                    <button class="btn danger" type="submit"><?= ic('x', 15) ?>驳回更新</button>
                </form>
            </div>
        </article>
    <?php endforeach; ?>

    <div class="section-head"><h2>已上架（账号上传）</h2><span class="count"><?= count($approvedApps) ?></span></div>
    <?php if (!$approvedApps): ?>
        <div class="empty"><?= ic('inbox', 26) ?><span>暂无账号上传的应用。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                            <a class="btn small" href="?download=app&amp;id=<?= h($id) ?>"><?= ic('download', 13) ?>下载</a>
                            <form method="post" class="inline" data-confirm="彻底删除这个应用记录、安装包和它的评分？不可恢复。">
                                <input type="hidden" name="action" value="app_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= h($id) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
    <?php endif; ?>

    <div class="section-head"><h2>已驳回</h2><span class="count"><?= count($rejectedApps) ?></span></div>
    <?php if (!$rejectedApps): ?>
        <div class="empty"><?= ic('inbox', 26) ?><span>没有已驳回的记录。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                            <form method="post" class="inline" data-confirm="彻底删除这条记录？不可恢复。">
                                <input type="hidden" name="action" value="app_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= h($id) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
    <?php endif; ?>

    <div class="section-head"><h2>官方清单</h2><span class="count"><?= count($officialApps) ?></span><span class="hint">market.json · 只读</span></div>
    <div class="table-wrap"><div class="table-scroll">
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
            <?php if (!$officialApps): ?><tr><td colspan="6" class="muted">空</td></tr><?php endif; ?>
            </tbody>
        </table>
    </div></div>
    <p class="muted small">官方条目由服务器上的 <code>update-server/market/market.json</code> 手工维护，这里只读。</p>
<?php endif; ?>

<?php if ($tab === 'users'): ?>
    <div class="section-head"><h2>注册用户</h2><span class="count"><?= count($chatUsers) ?></span></div>
    <?php if (!$chatUsers): ?>
        <div class="empty"><?= ic('users', 26) ?><span>还没有注册用户。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                        <td class="nowrap"><?= $online ? '<span class="pill ok"><i class="dot"></i>在线</span>' : '<span class="pill off"><i class="dot"></i>离线</span>' ?></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($user['created'] ?? 0))) ?></td>
                        <td><code><?= h((string)($user['ip'] ?? '')) ?></code></td>
                        <td class="nowrap">
                            <form method="post" class="inline" data-confirm="确定删除账号 <?= h($name) ?> 吗？其发布的应用与历史消息不会自动删除。">
                                <input type="hidden" name="action" value="user_delete"><?= csrf_field() ?>
                                <input type="hidden" name="name" value="<?= h($name) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除账号</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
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
    <div class="section-head"><h2>聊天消息</h2><span class="count"><?= count($chatMessages) ?></span></div>
    <div class="toolbar">
        <form method="get" class="filter-form">
            <input type="hidden" name="tab" value="messages">
            <div class="search">
                <?= ic('search', 16, 'search-ico') ?>
                <input type="text" name="q" class="input search-input" value="<?= h($q) ?>" placeholder="搜索昵称、内容或文件名" autocomplete="off" spellcheck="false">
                <button type="button" class="search-clear" aria-label="清空搜索" hidden><?= ic('x', 14) ?></button>
            </div>
            <?= dselect('scope', ['all' => '全部', 'public' => '公共大厅', 'private' => '私聊'], $scope, '消息范围') ?>
            <button class="btn primary" type="submit"><?= ic('filter', 15) ?>筛选</button>
        </form>
        <span class="spacer"></span>
        <form method="post" class="inline" data-confirm="确定清空全部聊天消息吗？不可恢复。">
            <input type="hidden" name="action" value="messages_clear"><?= csrf_field() ?>
            <button class="btn danger" type="submit"><?= ic('trash', 15) ?>清空全部消息</button>
        </form>
    </div>
    <?php if ($totalFiltered > count($shown)): ?>
        <p class="muted small">共匹配 <?= $totalFiltered ?> 条，下面只显示最新 200 条；可用搜索或筛选缩小范围。</p>
    <?php endif; ?>
    <?php if (!$shown): ?>
        <div class="empty"><?= ic('message', 26) ?><span>没有符合条件的消息。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                                <div class="attach"><?= ic((string)($file['kind'] ?? '') === 'image' ? 'image' : 'paperclip', 13) ?><?= (string)($file['kind'] ?? '') === 'image' ? '图片' : '文件' ?> · <?= h((string)($file['name'] ?? '')) ?> · <?= h(admin_fmt_size((int)($file['size'] ?? 0))) ?></div>
                            <?php endif; ?>
                        </td>
                        <td class="nowrap">
                            <form method="post" class="inline" data-confirm="删除这条消息？">
                                <input type="hidden" name="action" value="message_delete"><?= csrf_field() ?>
                                <input type="hidden" name="id" value="<?= (int)($msg['id'] ?? 0) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
    <?php endif; ?>
<?php endif; ?>

<?php if ($tab === 'files'): ?>
    <div class="section-head"><h2>聊天文件</h2><span class="count"><?= count($chatFiles) ?></span><span class="hint">共 <?= h(admin_fmt_size($fileStats['bytes'])) ?></span></div>
    <p class="muted small">文件按 MD5 去重保存，超过 14 天由聊天室自动清理；这里手动删除会同时删掉磁盘文件，引用它的消息将显示已过期。</p>
    <?php if (!$chatFiles): ?>
        <div class="empty"><?= ic('paperclip', 26) ?><span>暂无聊天文件。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                            <a class="btn small" href="?download=chatfile&amp;md5=<?= h((string)$md5) ?>"><?= ic('download', 13) ?>下载</a>
                            <form method="post" class="inline" data-confirm="删除聊天文件 <?= h((string)($row['name'] ?? '')) ?>？引用它的消息会变过期。">
                                <input type="hidden" name="action" value="file_delete"><?= csrf_field() ?>
                                <input type="hidden" name="md5" value="<?= h((string)$md5) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
    <?php endif; ?>
<?php endif; ?>

<?php if ($tab === 'reviews'): ?>
    <div class="section-head"><h2>评分反馈</h2><span class="count"><?= count($reviews) ?></span></div>
    <?php if (!$reviews): ?>
        <div class="empty"><?= ic('star', 26) ?><span>暂无评分。</span></div>
    <?php else: ?>
        <div class="table-wrap"><div class="table-scroll">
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
                        <td class="nowrap"><?= stars($rating) ?> <span class="muted small"><?= $rating ?></span></td>
                        <td><div class="msg-text"><?= h((string)($review['text'] ?? '')) ?></div></td>
                        <td class="nowrap"><?= h(admin_fmt_time((int)($review['t'] ?? 0))) ?></td>
                        <td class="nowrap">
                            <form method="post" class="inline" data-confirm="删除这条评价？">
                                <input type="hidden" name="action" value="review_delete"><?= csrf_field() ?>
                                <input type="hidden" name="appId" value="<?= h($appId) ?>">
                                <input type="hidden" name="owner" value="<?= h((string)($review['ownerKey'] ?? '')) ?>">
                                <button class="btn danger small" type="submit"><?= ic('trash', 13) ?>删除</button>
                            </form>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div></div>
    <?php endif; ?>
    <p class="muted small">每个账号对同一应用只保留一条评价，修改时覆盖；删除后该应用评分汇总会立刻变化。</p>
<?php endif; ?>

<?php if ($tab === 'system'): ?>
    <div class="section-head"><h2>更新发布</h2><span class="hint">只读</span></div>
    <div class="panel">
        <dl class="kv">
            <dt>当前版本</dt><dd><?= h($manifest['version'] !== '' ? $manifest['version'] : '未知') ?></dd>
            <dt>下载地址</dt><dd><code><?= h($manifest['url'] !== '' ? $manifest['url'] : '未发布') ?></code></dd>
            <dt>SHA-256</dt><dd><code><?= h($manifest['sha256'] !== '' ? $manifest['sha256'] : '未发布') ?></code></dd>
            <dt>更新说明</dt><dd style="white-space:pre-wrap"><?= h($manifest['notes']) ?></dd>
        </dl>
        <div class="actions">
            <a class="btn primary" href="../update-server/admin.php" target="_blank" rel="noopener"><?= ic('external', 15) ?>打开发布后台（上传更新器 / 同步站点）</a>
        </div>
        <p class="muted small">上传更新器、同步 GitHub 站点日志与发布包仍在原来的 <code>/update-server/admin.php</code>，这里不重复实现，避免两套逻辑打架。</p>
    </div>

    <div class="section-head"><h2>修改管理口令</h2></div>
    <div class="panel">
        <p class="muted small" style="margin-top:0">与 <code>/update-server/admin.php</code> 共用同一个口令，改完两边都生效。至少 8 位。</p>
        <form method="post">
            <input type="hidden" name="action" value="password"><?= csrf_field() ?>
            <div class="field-row">
                <div><label class="field-label" for="old">当前口令</label>
                    <div class="pw"><?= ic('lock', 16, 'pw-lead') ?><input id="old" class="input" type="password" name="old" autocomplete="current-password" required><button type="button" class="pw-toggle" aria-label="显示口令"><?= ic('eye', 16, 'ic-on') ?><?= ic('eye-off', 16, 'ic-off') ?></button></div>
                </div>
                <div><label class="field-label" for="new">新口令</label>
                    <div class="pw"><?= ic('lock', 16, 'pw-lead') ?><input id="new" class="input" type="password" name="new" autocomplete="new-password" minlength="8" required><button type="button" class="pw-toggle" aria-label="显示口令"><?= ic('eye', 16, 'ic-on') ?><?= ic('eye-off', 16, 'ic-off') ?></button></div>
                </div>
                <div><label class="field-label" for="confirm">确认新口令</label>
                    <div class="pw"><?= ic('lock', 16, 'pw-lead') ?><input id="confirm" class="input" type="password" name="confirm" autocomplete="new-password" minlength="8" required><button type="button" class="pw-toggle" aria-label="显示口令"><?= ic('eye', 16, 'ic-on') ?><?= ic('eye-off', 16, 'ic-off') ?></button></div>
                </div>
            </div>
            <div class="actions"><button class="btn primary" type="submit"><?= ic('check', 15) ?>保存新口令</button></div>
        </form>
    </div>

    <div class="section-head"><h2>数据文件</h2></div>
    <div class="panel">
        <dl class="kv">
            <dt>聊天账号</dt><dd><code>update-server/chat/users.php</code>（<?= count($chatUsers) ?> 个）</dd>
            <dt>聊天消息</dt><dd><code>update-server/chat/messages.php</code>（<?= count($chatMessages) ?> 条）</dd>
            <dt>聊天文件</dt><dd><code>update-server/chat/files.php</code> + <code>chat/files/</code>（<?= $fileStats['count'] ?> 个，14 天自动清理）</dd>
            <dt>应用上传</dt><dd><code>update-server/market/submissions.php</code>（待审 <?= $pendingUploadCount ?> · 更新 <?= $pendingUpdateCount ?> · 已上架 <?= count($approvedApps) ?> · 驳回 <?= count($rejectedApps) ?>）</dd>
            <dt>评分</dt><dd><code>update-server/market/reviews.php</code>（<?= count($reviews) ?> 条）</dd>
            <dt>应用内公告</dt><dd><code>update-server/notice/notices.php</code>（<?= count($notices) ?> 条）</dd>
            <dt>管理员口令</dt><dd><code>update-server/admin-password.php</code></dd>
        </dl>
    </div>
<?php endif; ?>

</main>
<div class="modal" id="confirm-modal" hidden>
    <div class="modal-mask" data-close></div>
    <div class="modal-card" role="alertdialog" aria-modal="true" aria-labelledby="confirm-title">
        <div class="modal-ico"><?= ic('alert', 20) ?></div>
        <h3 id="confirm-title">确认操作</h3>
        <p data-confirm-text></p>
        <div class="modal-actions">
            <button type="button" class="btn" data-close>取消</button>
            <button type="button" class="btn danger-solid" data-confirm-ok>确认</button>
        </div>
    </div>
</div>
<?php endif; ?>
<footer>
    <span>极宇训练器服务器后台 · 仅管理员可见</span>
    <span>数据直接读取 update-server 目录</span>
</footer>
<script>
(() => {
  const root = document.documentElement;
  try { if (localStorage.getItem('dzjs-theme') === 'dark') root.classList.add('dark'); } catch (_) {}
  document.querySelectorAll('[data-theme-toggle]').forEach((btn) => {
    btn.addEventListener('click', () => {
      root.classList.toggle('dark');
      try { localStorage.setItem('dzjs-theme', root.classList.contains('dark') ? 'dark' : 'light'); } catch (_) {}
    });
  });

  // 自绘下拉
  const closeSelect = (sel) => {
    sel.classList.remove('open');
    const btn = sel.querySelector('.dselect-btn');
    if (btn) btn.setAttribute('aria-expanded', 'false');
  };
  document.querySelectorAll('.dselect').forEach((sel) => {
    const btn = sel.querySelector('.dselect-btn');
    const input = sel.querySelector('input[type=hidden]');
    const label = sel.querySelector('.dselect-value');
    const options = Array.from(sel.querySelectorAll('.dselect-opt'));
    if (!btn || !input || !label) return;
    const open = () => {
      document.querySelectorAll('.dselect.open').forEach((o) => { if (o !== sel) closeSelect(o); });
      sel.classList.add('open');
      btn.setAttribute('aria-expanded', 'true');
    };
    btn.addEventListener('click', (e) => {
      e.stopPropagation();
      if (sel.classList.contains('open')) closeSelect(sel); else open();
    });
    options.forEach((opt, i) => {
      opt.tabIndex = -1;
      opt.addEventListener('click', () => {
        options.forEach((o) => {
          const on = o === opt;
          o.classList.toggle('is-selected', on);
          o.setAttribute('aria-selected', on ? 'true' : 'false');
        });
        input.value = opt.dataset.value || '';
        label.textContent = opt.textContent.trim();
        closeSelect(sel);
        btn.focus();
      });
      opt.addEventListener('keydown', (e) => {
        if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); opt.click(); }
        else if (e.key === 'ArrowDown') { e.preventDefault(); (options[i + 1] || options[0]).focus(); }
        else if (e.key === 'ArrowUp') { e.preventDefault(); (options[i - 1] || options[options.length - 1]).focus(); }
        else if (e.key === 'Escape') { e.preventDefault(); closeSelect(sel); btn.focus(); }
      });
    });
    sel.addEventListener('keydown', (e) => {
      if (e.key === 'Escape') { closeSelect(sel); btn.focus(); }
      else if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
        e.preventDefault();
        if (!sel.classList.contains('open')) { open(); return; }
        const idx = options.findIndex((o) => o.classList.contains('is-selected'));
        const next = e.key === 'ArrowDown' ? Math.min(options.length - 1, idx + 1) : Math.max(0, idx - 1);
        if (options[next]) options[next].focus();
      }
    });
  });
  document.addEventListener('click', (e) => {
    document.querySelectorAll('.dselect.open').forEach((sel) => { if (!sel.contains(e.target)) closeSelect(sel); });
  });

  // 自绘折叠
  document.querySelectorAll('.fold-btn').forEach((btn) => {
    btn.addEventListener('click', () => {
      const body = document.getElementById(btn.dataset.fold || '');
      const open = btn.getAttribute('aria-expanded') !== 'true';
      btn.setAttribute('aria-expanded', open ? 'true' : 'false');
      if (body) body.hidden = !open;
    });
  });

  // 搜索框清空按钮
  document.querySelectorAll('.search').forEach((wrap) => {
    const input = wrap.querySelector('input');
    const clear = wrap.querySelector('.search-clear');
    if (!input || !clear) return;
    const sync = () => { clear.hidden = input.value === ''; };
    input.addEventListener('input', sync);
    sync();
    clear.addEventListener('click', () => { input.value = ''; sync(); input.focus(); });
  });

  // 口令显示 / 隐藏
  document.querySelectorAll('.pw').forEach((wrap) => {
    const input = wrap.querySelector('input');
    const btn = wrap.querySelector('.pw-toggle');
    if (!input || !btn) return;
    btn.addEventListener('click', () => {
      const show = input.type === 'password';
      input.type = show ? 'text' : 'password';
      btn.classList.toggle('on', show);
      btn.setAttribute('aria-label', show ? '隐藏口令' : '显示口令');
    });
  });

  // 自绘确认框（替代原生 confirm）
  const modal = document.getElementById('confirm-modal');
  if (modal) {
    const textEl = modal.querySelector('[data-confirm-text]');
    const okBtn = modal.querySelector('[data-confirm-ok]');
    const cancelBtn = modal.querySelector('.modal-actions [data-close]');
    let pending = null;
    const closeModal = () => {
      modal.hidden = true;
      pending = null;
    };
    document.querySelectorAll('form[data-confirm]').forEach((form) => {
      form.addEventListener('submit', (e) => {
        if (form.dataset.confirmed === '1') return;
        e.preventDefault();
        pending = form;
        if (textEl) textEl.textContent = form.dataset.confirm || '确定执行这个操作吗？';
        modal.hidden = false;
        if (okBtn) okBtn.focus();
      });
    });
    if (okBtn) okBtn.addEventListener('click', () => {
      if (!pending) { closeModal(); return; }
      const form = pending;
      form.dataset.confirmed = '1';
      closeModal();
      form.submit();
    });
    modal.querySelectorAll('[data-close]').forEach((el) => el.addEventListener('click', closeModal));
    document.addEventListener('keydown', (e) => {
      if (modal.hidden) return;
      if (e.key === 'Escape') { e.preventDefault(); closeModal(); if (cancelBtn) cancelBtn.focus(); }
    });
  }
})();
</script>
</body>
</html>
