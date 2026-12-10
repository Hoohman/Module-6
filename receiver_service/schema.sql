CREATE TABLE IF NOT EXISTS messages (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    message_id UUID NOT NULL UNIQUE,
    source_service TEXT NOT NULL,
    timestamp_utc TIMESTAMPTZ NOT NULL,
    status TEXT NOT NULL CONSTRAINT messages_status_valid
        CHECK (status IN ('success', 'error')),
    payload JSONB NOT NULL CONSTRAINT messages_payload_object
        CHECK (jsonb_typeof(payload) = 'object'),
    received_at TIMESTAMPTZ NOT NULL DEFAULT now()
);