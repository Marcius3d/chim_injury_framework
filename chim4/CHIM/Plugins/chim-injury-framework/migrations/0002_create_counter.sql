-- Counters and reaction times. Each change is one atomic statement or a locked row, so two requests at the same
-- moment cannot lose a count or both pass the reaction cooldown (the global store has no atomic update).
CREATE TABLE counter (
    name TEXT PRIMARY KEY,
    value BIGINT NOT NULL DEFAULT 0
);

-- Wound events already counted. game.event.recorded runs at least once; the event id keeps a retry from counting twice.
CREATE TABLE seen_event (
    event_id BIGINT PRIMARY KEY,
    seen_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
);
