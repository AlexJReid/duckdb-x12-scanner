PRAGMA x12_macros;

-- Split composite elements or extract a 1-based sub-element with component_separator.
SELECT
    x12.comp(elements[1], component_separator)    AS sub_elements,
    x12.comp(elements[1], component_separator, 2) AS procedure_code
FROM read_x12('test/fixtures/claims_837_multi.edi')
WHERE tag = 'SV1';
