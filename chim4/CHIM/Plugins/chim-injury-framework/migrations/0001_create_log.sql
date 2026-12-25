-- Runs in the plugin's own schema, plugin_chim_injury_framework, so plain names land there.
-- Diagnostics log of the server and the game plugin (the CHIM (Legacy) table plugins.chim_injury_log).
CREATE TABLE log (
    id BIGSERIAL PRIMARY KEY,
    created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    source TEXT NOT NULL DEFAULT 'server',
    level TEXT NOT NULL DEFAULT 'info',
    message TEXT NOT NULL DEFAULT ''
);

CREATE INDEX log_source ON log (source, id);
