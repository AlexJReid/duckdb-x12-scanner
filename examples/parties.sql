PRAGMA x12_macros;

-- Parties and addresses (N1/N2/N3/N4/PER) across 810, 850, 855, 856, 832, etc.
SELECT party_loop, role_code, name, party_id, address_1, city, state, postal_code
FROM x12.parties((SELECT * FROM read_x12('samples/orders.edi')));
