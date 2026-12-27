PRAGMA x12_macros;

-- Audit envelope/encoding warnings in tolerant mode.
SELECT filename, sender_id, transaction_type, segment_index, tag, warning
FROM x12.warnings((SELECT * FROM read_x12('test/fixtures/warn_855_ge_control.edi', tolerant = true)));
