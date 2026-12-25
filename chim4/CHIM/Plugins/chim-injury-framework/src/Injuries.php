<?php

/**
 * CHIM Injury Framework for CHIM - shared server helpers (the CHIM port of lib/chim_injury.php).
 *
 * The game plugin (CHIMInjury.dll) owns the wounds. The server keeps the last report it sent, turns it into prompt
 * text, decides spoken reactions and keeps a diagnostics log. Settings live in plugin.json; the report, counters and
 * reaction times live in the plugin's global store; the log is the plugin's own "log" table.
 */
declare(strict_types=1);

namespace ChimInjuryFramework;

use Chim\Lib\Logger;
use Chim\Managers\PluginManager\Api\PluginContext;
use Throwable;

final class Injuries
{
    public const LOG_KEEP = 2000;
    public const STATE_MAX_AGE = 600;  // seconds: older wound reports are not used in prompts
    public const REACT_KINDS = ['combat', 'after_fight', 'heal'];
    public const COMMAND_ACTIONS = ['heal', 'treat', 'remove', 'heal_all', 'reset'];

    /**
     * Settings CHIMInjury.dll reads (key => type). Same keys as chimInjuryGameKeys() in CHIM (Legacy); the CHIM game
     * plugin reads them with CHIM_API pluginSetting*(). Severity settings are enums "1" to "3".
     */
    public const GAME_KEYS = [
        'enabled' => 'bool', 'debug' => 'bool', 'track_player' => 'bool', 'track_followers' => 'bool',
        'show_overlays' => 'bool', 'show_on_player' => 'bool', 'notifications' => 'bool', 'notify_min_severity' => 'int',
        'log_to_chim' => 'bool', 'log_min_severity' => 'int', 'min_damage_pct' => 'float', 'medium_damage_pct' => 'float',
        'severe_damage_pct' => 'float', 'max_wounds' => 'int', 'light_heal_days' => 'float', 'medium_heal_days' => 'float',
        'heal_min_amount' => 'float', 'min_sleep_hours' => 'float', 'overlay_strength' => 'int', 'animations' => 'bool',
        'anim_min_severity' => 'int', 'anim_episodes' => 'bool', 'anim_on_min_seconds' => 'float',
        'anim_on_max_seconds' => 'float', 'anim_off_min_seconds' => 'float', 'anim_off_max_seconds' => 'float',
        'reactions' => 'bool',
    ];

    // ------------------------------------------------------------------------------------------------------------
    // Global store: the last report, counters, reaction times
    // ------------------------------------------------------------------------------------------------------------

    /**
     * The last report of the game plugin: status, status_ts, state, state_ts and the playthrough it came from.
     *
     * @return array{status: array<string, mixed>, status_ts: int, state: array<string, mixed>, state_ts: int, playthrough_id: ?string}
     */
    public static function report(PluginContext $context): array
    {
        $report = $context->globalStore()->get('report', []);
        $report = is_array($report) ? $report : [];
        return [
            'status' => is_array($report['status'] ?? null) ? $report['status'] : [],
            'status_ts' => (int)($report['status_ts'] ?? 0),
            'state' => is_array($report['state'] ?? null) ? $report['state'] : ['actors' => []],
            'state_ts' => (int)($report['state_ts'] ?? 0),
            'playthrough_id' => is_string($report['playthrough_id'] ?? null) ? $report['playthrough_id'] : null,
        ];
    }

    /**
     * Wound state usable in a prompt of $playthroughId: younger than STATE_MAX_AGE and from that playthrough.
     *
     * @return array<string, mixed>
     */
    public static function freshState(PluginContext $context, ?string $playthroughId, ?int $now = null): array
    {
        $report = self::report($context);
        $now = $now ?? time();
        if ($now - $report['state_ts'] > self::STATE_MAX_AGE
            || ($playthroughId !== null && $report['playthrough_id'] !== null && $report['playthrough_id'] !== $playthroughId)) {
            return ['actors' => []];
        }
        return is_array($report['state']['actors'] ?? null) ? $report['state'] : ['actors' => []];
    }

    /** Drops the mirrored wound state, for example when a save loads: the game sends the loaded save's wounds next. */
    public static function forgetState(PluginContext $context): void
    {
        $report = $context->globalStore()->get('report', []);
        if (is_array($report) && isset($report['state'])) {
            unset($report['state'], $report['state_ts']);
            $context->globalStore()->set('report', $report);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Counters (own table "counter": "stat:<name>" counts, "react_at:<kind>" reaction times)
    // ------------------------------------------------------------------------------------------------------------

    /** @return array<string, int> */
    public static function stats(PluginContext $context): array
    {
        try {
            $db = $context->database();
            $rows = $db->fetchAll('SELECT name, value FROM ' . $db->table('counter') . " WHERE name LIKE 'stat:%' ORDER BY name");
        } catch (Throwable $e) {
            return [];
        }
        $stats = [];
        foreach ($rows as $row) {
            $stats[substr((string)$row['name'], 5)] = (int)$row['value'];
        }
        return $stats;
    }

    /** Adds one to a counter in a single statement, so requests at the same moment never lose a count. */
    public static function increment(PluginContext $context, string $key): void
    {
        try {
            $db = $context->database();
            $db->execute(
                'INSERT INTO ' . $db->table('counter') . ' AS c (name, value) VALUES (?, 1)'
                . ' ON CONFLICT (name) DO UPDATE SET value = c.value + 1',
                ['stat:' . $key]
            );
        } catch (Throwable $e) {
            // A counter must never break a game request.
        }
    }

    /**
     * True the first time a stored event id is seen. game.event.recorded runs at least once, so a retried wound
     * event is counted and logged once. Ids seen more than 7 days ago are forgotten (retries stop long before).
     */
    public static function firstSeen(PluginContext $context, int $eventId): bool
    {
        $db = $context->database();
        $new = $db->execute('INSERT INTO ' . $db->table('seen_event') . ' (event_id) VALUES (?) ON CONFLICT (event_id) DO NOTHING', [$eventId]) > 0;
        if ($new && random_int(1, 50) === 1) {
            $db->execute('DELETE FROM ' . $db->table('seen_event') . " WHERE seen_at < CURRENT_TIMESTAMP - INTERVAL '7 days'");
        }
        return $new;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Diagnostics log (own table "log"). source: server | game
    // ------------------------------------------------------------------------------------------------------------

    public static function log(PluginContext $context, string $level, string $message, string $source = 'server'): void
    {
        $levels = ['error' => Logger::ERROR, 'warn' => Logger::WARN, 'info' => Logger::INFO, 'debug' => Logger::DEBUG];
        if ($source === 'server') {
            $context->log($levels[$level] ?? Logger::INFO, $message);
        }
        self::logStore($context, $source, $level, $message);
    }

    public static function logStore(PluginContext $context, string $source, string $level, string $message): void
    {
        try {
            $db = $context->database();
            $db->execute(
                'INSERT INTO ' . $db->table('log') . ' (source, level, message) VALUES (?, ?, ?)',
                [substr($source, 0, 16), substr($level, 0, 16), mb_substr($message, 0, 1000)]
            );
            if (random_int(1, 50) === 1) {
                $db->execute(
                    'DELETE FROM ' . $db->table('log') . ' WHERE id <= (SELECT COALESCE(MAX(id), 0) - ? FROM ' . $db->table('log') . ')',
                    [self::LOG_KEEP]
                );
            }
        } catch (Throwable $e) {
            // Logging must never break a game request.
        }
    }

    /** @return list<array<string, mixed>> oldest first */
    public static function logFetch(PluginContext $context, int $limit = 200, ?string $source = null): array
    {
        $limit = max(1, min(self::LOG_KEEP, $limit));
        try {
            $db = $context->database();
            $rows = $source !== null
                ? $db->fetchAll('SELECT id, created_at, source, level, message FROM ' . $db->table('log') . ' WHERE source = ? ORDER BY id DESC LIMIT ' . $limit, [$source])
                : $db->fetchAll('SELECT id, created_at, source, level, message FROM ' . $db->table('log') . ' ORDER BY id DESC LIMIT ' . $limit);
            return array_reverse($rows);
        } catch (Throwable $e) {
            return [];
        }
    }

    public static function logClear(PluginContext $context): bool
    {
        try {
            $db = $context->database();
            $db->execute('DELETE FROM ' . $db->table('log'));
            return true;
        } catch (Throwable $e) {
            return false;
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Game -> server: status report (POST status)
    // ------------------------------------------------------------------------------------------------------------

    /**
     * Stores a status report (with the wound state) from CHIMInjury.dll. Same JSON as api/status.php in CHIM (Legacy).
     * Returns an error string or null.
     */
    public static function handleStatus(PluginContext $context, string $body, ?string $playthroughId): ?string
    {
        if (strlen($body) > 65536) {
            return 'too_large';
        }
        try {
            // Game strings are not always UTF-8; one odd name must not drop the whole report.
            $data = json_decode($body, true, 32, JSON_THROW_ON_ERROR | JSON_INVALID_UTF8_SUBSTITUTE);
        } catch (Throwable $e) {
            return 'invalid_json';
        }
        if (!is_array($data) || !in_array($data['plugin'] ?? '', ['chim_injury_framework', $context->id()], true)) {
            return 'wrong_plugin';
        }
        $lines = is_array($data['log_lines'] ?? null) ? array_slice($data['log_lines'], -300) : [];
        $state = $data['state'] ?? null;
        unset($data['log_lines'], $data['state']);
        $status = [];
        foreach ($data as $key => $value) {
            if (is_string($key) && (is_scalar($value) || $value === null)) {
                $status[substr($key, 0, 64)] = is_string($value) ? mb_substr($value, 0, 300) : $value;
            }
        }
        $report = self::report($context);
        $report['status'] = $status;
        $report['status_ts'] = time();
        if (is_array($state)) {
            $report['state'] = self::cleanState($state);
            $report['state_ts'] = time();
            $report['playthrough_id'] = $playthroughId;
        }
        $context->globalStore()->set('report', $report);
        foreach ($lines as $line) {
            if (!is_string($line) || trim($line) === '') {
                continue;
            }
            $level = 'info';
            if (preg_match('/\]\s*\[(error|warning|warn|info|debug|critical)\]/i', $line, $m)) {
                $level = strtolower($m[1]) === 'warning' ? 'warn' : strtolower($m[1]);
            }
            self::logStore($context, 'game', $level, $line);
        }
        return null;
    }

    /**
     * Keeps only known fields of the wound report (it ends up in prompts).
     *
     * @param array<string, mixed> $state
     * @return array<string, mixed>
     */
    public static function cleanState(array $state): array
    {
        $str = static fn($v, int $len = 80): string => mb_substr(trim((string)$v), 0, $len);
        $actors = [];
        foreach (array_slice(is_array($state['actors'] ?? null) ? $state['actors'] : [], 0, 40) as $a) {
            if (!is_array($a) || $str($a['name'] ?? '') === '') {
                continue;
            }
            $wounds = [];
            foreach (array_slice(is_array($a['wounds'] ?? null) ? $a['wounds'] : [], 0, 12) as $w) {
                if (!is_array($w)) {
                    continue;
                }
                $wounds[] = [
                    'key' => $str($w['key'] ?? '', 40),
                    'region' => $str($w['region'] ?? '', 20),
                    'type' => $str($w['type'] ?? '', 20),
                    'severity' => max(1, min(3, (int)($w['severity'] ?? 1))),
                    'treated' => !empty($w['treated']),
                    'arrow' => !empty($w['arrow']),
                    'age_days' => (float)($w['age_days'] ?? 0),
                    'heals_in_days' => (float)($w['heals_in_days'] ?? -1),
                    'label' => $str($w['label'] ?? 'wound', 40),
                    'by' => $str($w['by'] ?? ''),
                    'with' => $str($w['with'] ?? ''),
                ];
            }
            $actors[] = [
                'id' => preg_match('/^[0-9A-Fa-f]{1,8}$/', (string)($a['id'] ?? '')) ? strtoupper((string)$a['id']) : '',
                'name' => $str($a['name']),
                'player' => !empty($a['player']),
                'female' => !empty($a['female']),
                'follower' => !empty($a['follower']),
                'loaded' => !empty($a['loaded']),
                'overlays_shown' => (int)($a['overlays_shown'] ?? 0),
                'overlays_wanted' => (int)($a['overlays_wanted'] ?? 0),
                'wounds' => $wounds,
            ];
        }
        return [
            'game_days' => (float)($state['game_days'] ?? 0),
            'player_name' => $str($state['player_name'] ?? ''),
            'actors' => $actors,
        ];
    }

    // ------------------------------------------------------------------------------------------------------------
    // Server -> game: page commands (mod event "command")
    // ------------------------------------------------------------------------------------------------------------

    /**
     * Sends one page command (heal, remove a wound, ...) to the game as mod event CHIM_Plugin_chim_injury_framework_command.
     * The JSON is {"id", "action", "actor", "key"}, the fields of a CHIM (Legacy) "cmd=" line. False when no game
     * is connected or the push was dropped.
     */
    public static function sendCommand(PluginContext $context, string $action, string $actor = '', string $key = ''): bool
    {
        if (!in_array($action, self::COMMAND_ACTIONS, true)) {
            return false;
        }
        $actor = preg_match('/^[0-9A-Fa-f]{1,8}$/', $actor) ? strtoupper($actor) : '';
        $key = preg_match('/^[a-z_]{1,20}:[a-z]{1,12}$/', $key) ? $key : '';
        try {
            // One atomic statement, so two page POSTs at the same moment never share an id (the DLL runs each id once).
            // The first id is the current time, so ids stay new after a reinstall while the game keeps running.
            $db = $context->database();
            $id = (int)($db->fetchOne(
                'INSERT INTO ' . $db->table('counter') . ' AS c (name, value) VALUES (?, ?)'
                . ' ON CONFLICT (name) DO UPDATE SET value = c.value + 1 RETURNING value',
                ['command_seq', time()]
            )['value'] ?? 0);
            $sent = $context->game()->sendModEvent('command', ['id' => $id, 'action' => $action, 'actor' => $actor, 'key' => $key], (float)$id);
        } catch (Throwable $e) {
            $sent = false;
        }
        self::log($context, $sent ? 'info' : 'warn', ($sent ? 'Command sent to the game: ' : 'Command not sent (no game connected): ') . trim("{$action} {$actor} {$key}"));
        return $sent;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Wound text for prompts and the page
    // ------------------------------------------------------------------------------------------------------------

    public static function regionLabel(string $region): string
    {
        return [
            'head' => 'head', 'chest' => 'chest', 'back' => 'back', 'left_arm' => 'left arm', 'right_arm' => 'right arm',
            'left_leg' => 'left leg', 'right_leg' => 'right leg',
        ][$region] ?? str_replace('_', ' ', $region);
    }

    public static function severityLabel(int $severity): string
    {
        return [1 => 'light', 2 => 'medium', 3 => 'severe'][$severity] ?? 'light';
    }

    /** @param array<string, mixed> $w */
    public static function statusText(array $w): string
    {
        $cut = in_array($w['type'] ?? '', ['slash', 'pierce', 'maul'], true);
        if ((int)$w['severity'] >= 3) {
            if (!empty($w['treated'])) {
                return 'treated, needs rest';
            }
            return $cut ? 'untreated, bleeding' : 'untreated';
        }
        if ((float)($w['age_days'] ?? 0) < 0.1) {
            return 'fresh';
        }
        if ((float)($w['heals_in_days'] ?? -1) >= 0 && (float)$w['heals_in_days'] < 0.25) {
            return 'almost healed';
        }
        return 'healing';
    }

    /** "deep gash on the left arm (untreated, bleeding)" @param array<string, mixed> $w */
    public static function woundText(array $w): string
    {
        return sprintf('%s on the %s (%s)', $w['label'] ?? 'wound', self::regionLabel((string)($w['region'] ?? '')), self::statusText($w));
    }

    /** Worst wounds first, at most $max. @param list<array<string, mixed>> $wounds */
    public static function woundList(array $wounds, int $max = 3): string
    {
        usort($wounds, static fn($a, $b) => [(int)$b['severity'], empty($b['treated'])] <=> [(int)$a['severity'], empty($a['treated'])]);
        $parts = array_map([self::class, 'woundText'], array_slice($wounds, 0, $max));
        $more = count($wounds) - count($parts);
        return implode('; ', $parts) . ($more > 0 ? "; and {$more} lighter wound" . ($more > 1 ? 's' : '') : '');
    }

    /** @param array<string, mixed> $state */
    public static function findActor(array $state, string $name): ?array
    {
        $name = mb_strtolower(trim($name));
        if ($name === '') {
            return null;
        }
        foreach ($state['actors'] ?? [] as $a) {
            if (mb_strtolower((string)$a['name']) === $name) {
                return $a;
            }
        }
        return null;
    }

    /**
     * Builds the prompt additions for the NPC who is about to speak.
     * $nearbyNames: names CHIM sees near the NPC (null = unknown, then the player and loaded followers count).
     *
     * @param array<string, mixed> $state
     * @param list<string>|null $nearbyNames
     * @return array{self: string, nearby: string}
     */
    public static function buildPromptParts(PluginContext $context, array $state, string $speaker, ?array $nearbyNames): array
    {
        $out = ['self' => '', 'nearby' => ''];
        if ($context->setting('enabled') !== true) {
            return $out;
        }
        $speakerLower = mb_strtolower(trim($speaker));
        if ($context->setting('inject_self') === true) {
            $me = self::findActor($state, $speaker);
            if ($me && !empty($me['wounds']) && empty($me['player'])) {
                $out['self'] = strtr(self::text($context, 'self_template'), ['{INJURIES}' => self::woundList($me['wounds'])]);
            }
        }
        if ($context->setting('inject_nearby') === true) {
            $near = $nearbyNames === null ? null : array_map(static fn($n) => mb_strtolower(trim((string)$n)), $nearbyNames);
            $parts = [];
            foreach ($state['actors'] ?? [] as $a) {
                if (empty($a['wounds']) || mb_strtolower((string)$a['name']) === $speakerLower) {
                    continue;
                }
                $here = !empty($a['player']) || ($near === null ? !empty($a['loaded']) : in_array(mb_strtolower((string)$a['name']), $near, true));
                if (!$here) {
                    continue;
                }
                $parts[] = $a['name'] . ': ' . self::woundList($a['wounds'], 2);
                if (count($parts) >= 4) {
                    break;
                }
            }
            if ($parts) {
                $out['nearby'] = strtr(self::text($context, 'nearby_template'), ['{INJURIES}' => implode(' | ', $parts)]);
            }
        }
        return $out;
    }

    /** A text setting, or its manifest default when the player emptied it. */
    private static function text(PluginContext $context, string $key): string
    {
        $value = trim((string)$context->setting($key));
        return $value !== '' ? $value : (string)(self::DEFAULT_TEXTS[$key] ?? '');
    }

    // Same as the manifest defaults; used when a text setting was saved empty.
    private const DEFAULT_TEXTS = [
        'self_template' => 'Your current injuries: {INJURIES}. They hurt; let them show in how you speak and act when it fits, without listing them.',
        'nearby_template' => 'Visible injuries of people here: {INJURIES}.',
        'tpl_combat' => 'Someone was badly hurt in the middle of the fight: {DETAILS} {NPC} reacts out loud right now, in character (pain, anger or fear).',
        'tpl_after_fight' => 'The fight is over. {NPC} reacts to the injuries from it, in character: their own wounds first if they are hurt, otherwise the others\' wounds. Injuries: {DETAILS}',
        'tpl_heal' => '{NPC} reacts to this healing, in character (relief, thanks, or that it still hurts). What happened: {DETAILS}',
    ];

    // ------------------------------------------------------------------------------------------------------------
    // Spoken reactions (CHIM_API.RequestTurn with event plugin.chim-injury-framework.wound)
    // ------------------------------------------------------------------------------------------------------------

    public static function reasonText(string $reason): string
    {
        return [
            'ok' => 'allowed',
            'disabled' => 'reactions are turned off',
            'kind_disabled' => 'this kind of reaction is turned off',
            'unknown_kind' => 'unknown reaction',
            'min_gap' => 'another reaction was just spoken',
            'cooldown' => 'cooldown',
            'chance' => 'chance roll',
        ][$reason] ?? $reason;
    }

    /**
     * Chance, gap and cooldown policy of one reaction, decided under a row lock so two turns asked for at the same
     * moment cannot both pass. $speak builds the answer; the reaction time is written only after it returned, so a
     * reaction that could not be built uses no cooldown. Returns [reason, answer], answer null unless reason is "ok".
     *
     * @template T
     * @param callable(): T $speak
     * @return array{0: string, 1: T|null}
     */
    public static function claimReaction(PluginContext $context, string $kind, callable $speak, ?int $now = null): array
    {
        $now = $now ?? time();
        if ($context->setting('enabled') !== true || $context->setting('reactions') !== true) {
            return ['disabled', null];
        }
        if (!in_array($kind, self::REACT_KINDS, true)) {
            return ['unknown_kind', null];
        }
        if ($context->setting("react_{$kind}") !== true) {
            return ['kind_disabled', null];
        }
        $gap = max(0, (int)$context->setting('react_min_gap'));
        $cooldown = max(0, (int)$context->setting("react_{$kind}_cooldown"));
        $chance = max(0, min(100, (int)$context->setting("react_{$kind}_chance")));
        $db = $context->database();
        $table = $db->table('counter');
        $names = ['react_at:any', "react_at:{$kind}"];
        return $db->transactional(static function () use ($context, $db, $table, $names, $kind, $now, $gap, $cooldown, $chance, $speak): array {
            $db->execute("INSERT INTO {$table} (name, value) VALUES (?, 0), (?, 0) ON CONFLICT (name) DO NOTHING", $names);
            $last = [];
            foreach ($db->fetchAll("SELECT name, value FROM {$table} WHERE name IN (?, ?) FOR UPDATE", $names) as $row) {
                $last[substr((string)$row['name'], 9)] = (int)$row['value'];
            }
            if ($gap > 0 && $now - ($last['any'] ?? 0) < $gap) {
                return ['min_gap', null];
            }
            if ($cooldown > 0 && $now - ($last[$kind] ?? 0) < $cooldown) {
                return ['cooldown', null];
            }
            if ($chance < 100 && random_int(1, 100) > $chance) {
                return ['chance', null];
            }
            $answer = $speak();
            $db->execute("UPDATE {$table} SET value = ? WHERE name IN (?, ?)", [$now, ...$names]);
            self::increment($context, 'react_allowed');
            return ['ok', $answer];
        });
    }

    /** Word limit of a reaction (0 = none). During combat the combat limit also applies to the other kinds. */
    public static function wordLimit(PluginContext $context, string $kind, bool $combat): int
    {
        $limits = [max(0, (int)$context->setting("react_{$kind}_words"))];
        if ($combat && $kind !== 'combat') {
            $limits[] = max(0, (int)$context->setting('react_combat_words'));
        }
        $limits = array_filter($limits);
        return $limits ? max(3, min($limits)) : 0;
    }

    public static function buildReaction(PluginContext $context, string $kind, string $npc, string $details): string
    {
        $template = self::text($context, "tpl_{$kind}");
        if (strpos($template, '{DETAILS}') === false) {
            $template .= ' {DETAILS}';
        }
        return strtr($template, ['{NPC}' => $npc !== '' ? $npc : 'The follower', '{DETAILS}' => $details]);
    }

    // ------------------------------------------------------------------------------------------------------------
    // Diagnostic file
    // ------------------------------------------------------------------------------------------------------------

    public static function diagnosticReport(PluginContext $context): string
    {
        $report = self::report($context);
        $stats = self::stats($context);
        $out = [];
        $out[] = 'CHIM Injury Framework diagnostic report (CHIM plugin ' . $context->id() . ')';
        $out[] = 'Created: ' . gmdate('Y-m-d H:i:s') . ' UTC';
        $out[] = 'Server plugin version: ' . $context->version();
        $out[] = 'PHP: ' . PHP_VERSION;
        $out[] = '';
        $out[] = '== Game plugin (last report ' . ($report['status_ts'] > 0 ? gmdate('Y-m-d H:i:s', $report['status_ts']) . ' UTC' : 'never') . ') ==';
        foreach ($report['status'] as $key => $value) {
            $out[] = sprintf('%-22s %s', $key . ':', is_bool($value) ? ($value ? 'true' : 'false') : (string)$value);
        }
        $out[] = '';
        $out[] = '== Wounds (last report) ==';
        foreach ($report['state']['actors'] ?? [] as $a) {
            $out[] = sprintf('%s [%s]%s%s: %s', $a['name'], $a['id'], !empty($a['player']) ? ' player' : '', !empty($a['follower']) ? ' follower' : '',
                empty($a['wounds']) ? 'no wounds' : self::woundList($a['wounds'], 12));
        }
        $out[] = '';
        $out[] = '== Counters ==';
        foreach ($stats as $key => $value) {
            $out[] = sprintf('%-24s %d', $key . ':', $value);
        }
        $out[] = '';
        $out[] = '== Settings ==';
        $reactKeys = [];
        foreach (self::REACT_KINDS as $kind) {
            array_push($reactKeys, "react_{$kind}", "react_{$kind}_chance", "react_{$kind}_cooldown", "react_{$kind}_words");
        }
        foreach (array_merge(array_keys(self::GAME_KEYS), ['include_wound', 'inject_self', 'inject_nearby', 'react_min_gap'], $reactKeys) as $key) {
            $value = $context->setting($key);
            $out[] = sprintf('%-24s %s', $key . ':', is_bool($value) ? ($value ? '1' : '0') : (string)$value);
        }
        $out[] = '';
        $out[] = '== Log (server and game, oldest first) ==';
        foreach (self::logFetch($context, self::LOG_KEEP) as $row) {
            $out[] = sprintf('%s [%s/%s] %s', $row['created_at'] ?? '', $row['source'] ?? '', $row['level'] ?? '', $row['message'] ?? '');
        }
        $out[] = '';
        $out[] = 'Full game log: Documents\\My Games\\Skyrim Special Edition\\SKSE\\chim-injury.log';
        return implode("\n", $out) . "\n";
    }
}
