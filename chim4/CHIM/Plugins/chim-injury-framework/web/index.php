<?php

/**
 * CHIM Injury Framework for CHIM - the Injuries page (Server Plugins -> CHIM Injury Framework -> Open).
 *
 * Status of the game plugin, every tracked person with their wounds, the page commands (heal, remove, reset) and the
 * diagnostics log. The settings are not here: Server Plugins and the in-game Plugins window draw them from plugin.json.
 * chim runs this file with $web (PluginWebRequest) and $context, inside its page shell.
 */
declare(strict_types=1);

use Chim\Managers\PluginManager\Api\PluginContext;
use Chim\Managers\PluginManager\Api\PluginWebRequest;
use ChimInjuryFramework\Injuries;

/** @var PluginWebRequest $web */
/** @var PluginContext $context */

$h = static fn ($value): string => htmlspecialchars((string)$value, ENT_QUOTES, 'UTF-8');
$request = $web->request;
$query = $request->getQueryParams();
// Server Plugins > Open frames this page with chim_embed=1 (no CHIM menus); redirects and links keep it.
$embed = ($query['chim_embed'] ?? null) === '1' ? '&chim_embed=1' : '';

if (isset($query['download'])) {
    header('Content-Type: text/plain; charset=utf-8');
    header('Content-Disposition: attachment; filename="chim-injury-diagnostics-' . gmdate('Ymd-His') . '.txt"');
    echo Injuries::diagnosticReport($context);
    return;
}

/**
 * Page POSTs must come from the page itself: browsers send Sec-Fetch-Site and Origin, so another website cannot
 * send commands through the user's browser. It works from any machine that reaches the server.
 */
$sameOrigin = static function () use ($request): bool {
    $site = strtolower($request->getHeaderLine('Sec-Fetch-Site'));
    if ($site !== '' && $site !== 'same-origin' && $site !== 'none') {
        return false;
    }
    $origin = $request->getHeaderLine('Origin');
    if ($origin !== '' && $origin !== 'null') {
        $host = strtolower((string)parse_url($origin, PHP_URL_HOST));
        $port = parse_url($origin, PHP_URL_PORT);
        // The Host the browser sent, with its port (the PSR-7 Host header can lack the port).
        $requestHost = strtolower((string)($request->getServerParams()['HTTP_HOST'] ?? $request->getHeaderLine('Host')));
        if ($requestHost !== '' && $host . ($port ? ':' . $port : '') !== $requestHost) {
            return false;
        }
    }
    return true;
};

if ($web->method() === 'POST') {
    $post = (array)($request->getParsedBody() ?? []);
    $action = (string)($post['action'] ?? '');
    if (!$sameOrigin()) {
        $note = 'refused';
        Injuries::log($context, 'warn', 'Refused a page command from another website');
    } elseif ($action === 'clear_log') {
        $note = Injuries::logClear($context) ? 'log_cleared' : 'failed';
    } elseif (in_array($action, Injuries::COMMAND_ACTIONS, true)) {
        $note = Injuries::sendCommand($context, $action, (string)($post['actor'] ?? ''), (string)($post['key'] ?? '')) ? 'sent' : 'not_sent';
    } else {
        $note = 'failed';
    }
    header('Location: ' . $web->baseUrl . 'index.php?note=' . $note . (isset($query['source']) ? '&source=' . rawurlencode((string)$query['source']) : '') . $embed);
    http_response_code(303);
    return;
}

$notes = [
    'sent' => ['ok', 'Sent to the game. It applies it right away while a save is loaded.'],
    'not_sent' => ['err', 'Not sent: no game is connected to CHIM right now. Load a save and try again.'],
    'log_cleared' => ['ok', 'Diagnostics log cleared.'],
    'refused' => ['err', 'Refused: this change did not come from the plugin page itself.'],
    'failed' => ['err', 'That did not work.'],
];
$note = $notes[(string)($query['note'] ?? '')] ?? null;

$report = Injuries::report($context);
$status = $report['status'];
$statusTs = $report['status_ts'];
$statusAge = $statusTs > 0 ? time() - $statusTs : null;
$gameOnline = $statusAge !== null && $statusAge < 60;
$stats = Injuries::stats($context);
$logSource = in_array($query['source'] ?? '', ['game', 'server'], true) ? (string)$query['source'] : null;
$logRows = Injuries::logFetch($context, 150, $logSource);
$actors = $report['state']['actors'] ?? [];
usort($actors, static fn($a, $b) => [empty($a['player']), -count($a['wounds'] ?? [])] <=> [empty($b['player']), -count($b['wounds'] ?? [])]);

$healsIn = static function (array $w): string {
    $days = (float)($w['heals_in_days'] ?? -1);
    if ($days < 0) {
        return !empty($w['treated']) ? 'after sleeping in a bed' : 'needs healing magic or a potion';
    }
    if ($days < 1) {
        return 'in about ' . max(1, (int)round($days * 24)) . ' h';
    }
    return 'in about ' . number_format($days, 1) . ' days';
};
$button = static fn (string $action, string $label, string $actor = '', string $key = '', string $class = 'small secondary', string $confirm = ''): string =>
    '<form method="post" class="chim-injury__inline-form">'
    . '<input type="hidden" name="action" value="' . $h($action) . '">'
    . ($actor !== '' ? '<input type="hidden" name="actor" value="' . $h($actor) . '">' : '')
    . ($key !== '' ? '<input type="hidden" name="key" value="' . $h($key) . '">' : '')
    . '<button type="submit" class="' . $h($class) . '"' . ($confirm !== '' ? ' onclick="return confirm(' . $h(json_encode($confirm)) . ');"' : '') . '>' . $h($label) . '</button></form>';
?>
<link rel="stylesheet" href="<?= $h($web->baseUrl) ?>style.css">
<div class="chim-injury">
  <?php if ($note): ?><div class="chim-injury__msg chim-injury__msg--<?= $h($note[0]) ?>"><?= $h($note[1]) ?></div><?php endif; ?>

  <section>
    <h2>Status</h2>
    <table class="chim-injury__kv">
      <tr><td>Game plugin (CHIMInjury.dll)</td><td>
        <?php if ($statusTs === 0): ?><span class="bad">no report yet</span> <span class="muted">start the game and load a save; this needs the CHIM build of CHIMInjury.dll (the CHIM (Legacy) one never reports here)</span>
        <?php elseif ($gameOnline): ?><span class="good">connected</span> <span class="muted">v<?= $h($status['version'] ?? '?') ?>, Skyrim <?= $h($status['game_version'] ?? '?') ?>, last report <?= (int)$statusAge ?> s ago</span>
        <?php else: ?><span class="muted">offline, last report <?= $h(gmdate('Y-m-d H:i', $statusTs)) ?> UTC</span><?php endif; ?>
      </td></tr>
      <tr><td>RaceMenu (wounds on the body)</td><td>
        <?php if ($statusTs === 0): ?><span class="muted">unknown</span>
        <?php elseif (!empty($status['racemenu_loaded'])): ?><span class="good">found</span> <span class="muted"><?= $h($status['racemenu_version'] ?? '') ?>, <?= (int)($status['overlay_slots'] ?? 0) ?> body overlay slots</span>
          <?php if ((int)($status['overlay_slots_short'] ?? 0) > 0): ?> <span class="warn">(sometimes not enough free slots: raise iNumOverlays under [Overlays/Body] in skee64.ini)</span><?php endif; ?>
        <?php else: ?><span class="bad">not found</span> <span class="muted">wounds work, but are not drawn on the body</span><?php endif; ?>
      </td></tr>
      <tr><td>Wound animations</td><td>
        <?php if ($statusTs === 0): ?><span class="muted">unknown</span>
        <?php elseif (!empty($status['anim_plugin'])): ?><span class="good">animation pack found</span> <span class="muted">(CHIMInjury_Animations.esp, <?= (int)($status['anim_actors'] ?? 0) ?> wounded people use it now)</span>
        <?php else: ?><span class="muted">no animation pack (optional)</span><?php endif; ?>
      </td></tr>
      <tr><td>This session: hits checked / wounds / healed (magic, rest, time)</td><td><?= (int)($status['hits_seen'] ?? 0) ?> / <?= (int)($status['wounds_made'] ?? 0) ?> / <?= (int)($status['healed_magic'] ?? 0) ?>, <?= (int)($status['healed_rest'] ?? 0) ?>, <?= (int)($status['healed_time'] ?? 0) ?></td></tr>
      <tr><td>Wound events saved by CHIM / prompts with injuries</td><td><?= (int)($stats['events'] ?? 0) ?> / <?= (int)($stats['injected'] ?? 0) ?></td></tr>
      <tr><td>Spoken reactions: asked / allowed by the server</td><td><?= (int)($stats['react_requests'] ?? 0) ?> / <?= (int)($stats['react_allowed'] ?? 0) ?></td></tr>
      <?php if (!empty($status['last_error'])): ?><tr><td>Last error in game</td><td class="bad"><?= $h($status['last_error']) ?></td></tr><?php endif; ?>
    </table>
  </section>

  <section>
    <h2>Wounds</h2>
    <?php if (!$actors): ?><p class="muted">No report from the game yet. Load a save; the player and followers appear here.</p><?php endif; ?>
    <?php foreach ($actors as $a): ?>
      <h3><?= $h($a['name']) ?> <span class="muted"><?= !empty($a['player']) ? 'player' : (!empty($a['follower']) ? 'follower' : 'not following now') ?><?= !empty($a['wounds']) && (int)$a['overlays_wanted'] > 0 ? ', ' . (int)$a['overlays_shown'] . '/' . (int)$a['overlays_wanted'] . ' shown on the body' : '' ?></span></h3>
      <?php if (empty($a['wounds'])): ?>
        <p class="muted">No wounds.</p>
      <?php else: ?>
        <div class="chim-injury__scroll"><table>
          <thead><tr><th scope="col">Wound</th><th scope="col">Where</th><th scope="col">Severity</th><th scope="col">Status</th><th scope="col">Heals</th><th scope="col">From</th><th scope="col"></th></tr></thead>
          <tbody>
          <?php foreach ($a['wounds'] as $w): ?>
            <tr>
              <td><?= $h($w['label']) ?></td>
              <td><?= $h(Injuries::regionLabel((string)$w['region'])) ?></td>
              <td class="sev<?= (int)$w['severity'] ?>"><?= $h(Injuries::severityLabel((int)$w['severity'])) ?></td>
              <td><?= $h(Injuries::statusText($w)) ?></td>
              <td><?= $h($healsIn($w)) ?></td>
              <td class="muted"><?= $h(trim($w['by'] . ($w['with'] !== '' ? ' (' . $w['with'] . ')' : ''))) ?></td>
              <td><?= $button('remove', 'Remove', (string)$a['id'], (string)$w['key']) ?></td>
            </tr>
          <?php endforeach; ?>
          </tbody>
        </table></div>
        <div class="chim-injury__row">
          <?= $button('treat', 'Heal Like A Potion', (string)$a['id'], '', 'small') ?>
          <?= $button('heal', 'Heal Everything', (string)$a['id']) ?>
        </div>
      <?php endif; ?>
    <?php endforeach; ?>
    <?php if ($actors): ?>
      <div class="chim-injury__row">
        <?= $button('heal_all', 'Heal Everyone', '', '', 'secondary') ?>
        <?= $button('reset', 'Remove All Wounds And Overlays', '', '', 'secondary', 'Remove all wounds and wound overlays? Use this before uninstalling.') ?>
      </div>
      <p class="muted">Commands reach the game right away while a save is loaded. Before uninstalling, press <em>Remove All Wounds And Overlays</em> with your followers nearby, then save.</p>
    <?php endif; ?>
  </section>

  <section>
    <h2>Diagnostics</h2>
    <p class="muted">If something does not work, create a diagnostic file and send it with your report. It contains versions, settings, wounds and the log below (no API keys or dialogue). Settings are on Server Plugins and in the in-game Plugins window.</p>
    <div class="chim-injury__row">
      <a class="button" href="?download=1">Create Diagnostic File</a>
      <?= $button('clear_log', 'Clear Log', '', '', 'secondary') ?>
      <span class="muted">Show:</span>
      <a class="button secondary" href="?<?= $h(substr($embed, 1)) ?>">All</a>
      <a class="button secondary" href="?source=game<?= $h($embed) ?>">Game</a>
      <a class="button secondary" href="?source=server<?= $h($embed) ?>">Server</a>
    </div>
    <p class="muted">The complete game log is on the gaming PC: <code>Documents\My Games\Skyrim Special Edition\SKSE\chim-injury.log</code>.</p>
    <div class="chim-injury__log"><?php if (!$logRows): ?><span class="muted">No log entries yet.</span><?php endif; ?><?php foreach ($logRows as $row): ?><div class="<?= $h($row['level']) ?>"><span class="chim-injury__tag"><?= $h($row['source']) ?></span> <?= $h($row['source'] === 'game' ? $row['message'] : ($row['created_at'] . ' ' . $row['message'])) ?></div><?php endforeach; ?></div>
  </section>
  <p class="muted">Wound textures: <em>Wounds Overlays For RaceMenu</em> by JaySerpa. Made by Marcius3d.</p>
</div>
