; inherits: gti

(markup_name) @tag
((markup_name) @type
  (#lua-match? @type "^[A-Z]"))
((markup_name) @type
  (#lua-match? @type "::"))
(markup_attribute_name) @tag.attribute
(markup_text) @spell

; The inherited operator captures also match angle brackets.
([
  (markup_start_tag ["<" ">"] @tag.delimiter)
  (markup_end_tag ["</" ">"] @tag.delimiter)
  (markup_self_closing_tag ["<" "/>"] @tag.delimiter)
  (markup_expression ["{" "}"] @punctuation.special)
  (markup_spread ["{" "}"] @punctuation.special)
] (#set! priority 105))
