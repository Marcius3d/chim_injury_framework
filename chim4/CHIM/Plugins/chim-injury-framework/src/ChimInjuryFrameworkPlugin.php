<?php

/**
 * CHIM Injury Framework for CHIM - entry class.
 *
 * What CHIM (Legacy) did in prerequest.php, context_pre.php and api/*.php, done with the CHIM plugin API:
 * - prompt sections with the speaker's own wounds and the visible wounds of others (was chimRegisterPromptInjection);
 * - wound events arrive as plugin.chim-injury-framework.wound context events (was the info_injury logMessage);
 * - spoken reactions are turns the game asks for with that event type (was the [chim_injury ...] instruction and decide.php);
 * - POST status takes the game plugin's report (was api/status.php); settings come from plugin.json (was api/config.php).
 */
declare(strict_types=1);

namespace ChimInjuryFramework;

use Chim\Managers\PluginManager\Api\Hooks;
use Chim\Managers\PluginManager\Api\Payload\ApiResponse;
use Chim\Managers\PluginManager\Api\Payload\ContextSectionsPayload;
use Chim\Managers\PluginManager\Api\Payload\GameEventRecordedEvent;
use Chim\Managers\PluginManager\Api\Payload\SaveEvent;
use Chim\Managers\PluginManager\Api\Payload\TurnRequestedPayload;
use Chim\Managers\PluginManager\Api\PluginContext;
use Chim\Managers\PluginManager\Api\PluginInterface;
use Chim\Managers\PluginManager\Api\PluginRegistrar;
use Chim\Managers\PluginManager\Api\PluginRoute;

final class ChimInjuryFrameworkPlugin implements PluginInterface
{
    private const WOUND_EVENT = 'plugin.chim-injury-framework.wound';

    public function register(PluginRegistrar $registrar): void
    {
        $context = $registrar->context();

        $registrar->promptSection('injuries_self', fn (ContextSectionsPayload $turn): array => $this->promptLines($context, $turn, 'self'), after: 'character');
        $registrar->promptSection('injuries_nearby', fn (ContextSectionsPayload $turn): array => $this->promptLines($context, $turn, 'nearby'), after: 'nearby_actors');
        $registrar->filter(Hooks::PLUGIN_TURN_REQUESTED, fn (TurnRequestedPayload $turn): TurnRequestedPayload => $this->answerTurn($context, $turn));
        $registrar->on(Hooks::GAME_EVENT_RECORDED, fn (GameEventRecordedEvent $event) => $this->noteEvent($context, $event));
        // A loaded save has its own wounds; the game plugin reports them a few seconds later.
        $registrar->on(Hooks::SAVE_LOADED, fn (SaveEvent $save) => Injuries::forgetState($context));

        $registrar->route('POST', 'status', fn (PluginRoute $route): ApiResponse => $this->status($context, $route));
        $registrar->route('GET', 'wounds', fn (PluginRoute $route): ApiResponse => $this->wounds($context));
    }

    /**
     * Lines of one prompt section: 'self' (the speaker's own wounds) or 'nearby' (visible wounds of the player and
     * followers around). Both are built from the same report, so a turn reads it once per section.
     *
     * @return list<string>
     */
    private function promptLines(PluginContext $context, ContextSectionsPayload $turn, string $part): array
    {
        $state = Injuries::freshState($context, $turn->playthroughId);
        if (empty($state['actors'])) {
            return [];
        }
        // Names CHIM sees near the NPC; comments and other short turns carry no sections, so "unknown" there.
        $nearby = null;
        $rows = $turn->sections['nearbyActors'] ?? null;
        if (is_array($rows) && $rows !== []) {
            $nearby = [];
            foreach ($rows as $row) {
                if (is_array($row) && is_string($row['name'] ?? null)) {
                    $nearby[] = $row['name'];
                }
            }
        }
        $parts = Injuries::buildPromptParts($context, $state, (string)($turn->npcName ?? ''), $nearby);
        if ($part === 'self' && ($parts['self'] !== '' || $parts['nearby'] !== '')) {
            Injuries::increment($context, 'injected');
        }
        // A prompt section line holds at most 2,000 bytes; a longer one would throw.
        return $parts[$part] !== '' ? [mb_strcut($parts[$part], 0, 2000, 'UTF-8')] : [];
    }

    /**
     * Answers a reaction the game asks for (CHIM_API.RequestTurn on event type wound, details {kind, details, combat}):
     * one short line with the configured instruction and word limit, or a skip from the chance and cooldown policy.
     */
    private function answerTurn(PluginContext $context, TurnRequestedPayload $turn): TurnRequestedPayload
    {
        if ($turn->name() !== 'wound') {
            return $turn->skip('unknown_event');
        }
        $kind = preg_replace('/[^a-z_]/', '', strtolower((string)($turn->details['kind'] ?? '')));
        $details = trim((string)($turn->details['details'] ?? ''));
        $combat = $turn->inCombat || !empty($turn->details['combat']);
        Injuries::increment($context, 'react_requests');
        // Only a known kind has react_<kind>_words; claimReaction skips any other kind as unknown_kind.
        $words = in_array($kind, Injuries::REACT_KINDS, true) ? Injuries::wordLimit($context, $kind, $combat) : 0;
        // The answer is built inside the claim: when speak() refuses it, no cooldown is used and nothing is counted.
        [$reason, $answer] = Injuries::claimReaction($context, $kind, fn (): TurnRequestedPayload => $turn->speak(
            mb_substr(Injuries::buildReaction($context, $kind, $turn->speakerName, $details), 0, 4000),
            ['max_words' => $words > 0 ? min(60, $words) : 60],
        ));
        if ($answer === null) {
            Injuries::log($context, 'info', "Reaction ({$kind}) for {$turn->speakerName} skipped: " . Injuries::reasonText($reason));
            return $turn->skip($reason);
        }
        Injuries::log($context, 'info', "Reaction ({$kind}) sent to CHIM for {$turn->speakerName}: {$details}");
        return $answer;
    }

    /** Counts and logs the wound events CHIM stored, once per event id (deferred, so the game never waits on it). */
    private function noteEvent(PluginContext $context, GameEventRecordedEvent $event): void
    {
        // Deferred events run at least once: a retry of an event already counted does nothing.
        if ($event->eventType !== self::WOUND_EVENT || !Injuries::firstSeen($context, $event->eventId)) {
            return;
        }
        Injuries::increment($context, 'events');
        Injuries::log($context, 'info', 'Event: ' . (string)($event->payload['text'] ?? ''));
    }

    /** POST status: the game plugin's report, sent through CHIM's connection (CHIM_API callRoute). */
    private function status(PluginContext $context, PluginRoute $route): ApiResponse
    {
        if (!$route->fromGame()) {
            return new ApiResponse(403, ['ok' => false, 'error' => 'game_only']);
        }
        $error = Injuries::handleStatus($context, $route->body, (string)($route->game['playthrough_id'] ?? '') ?: null);
        return $error === null ? new ApiResponse(200, ['ok' => true]) : new ApiResponse(400, ['ok' => false, 'error' => $error]);
    }

    /** GET wounds: the last report, for pages and tools. */
    private function wounds(PluginContext $context): ApiResponse
    {
        $report = Injuries::report($context);
        return new ApiResponse(200, [
            'reported_at' => $report['state_ts'] ?: null,
            'game_online' => $report['status_ts'] > 0 && time() - $report['status_ts'] < 60,
            'actors' => $report['state']['actors'] ?? [],
        ]);
    }
}
