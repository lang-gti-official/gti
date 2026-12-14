; inherits: gti

; Keep names and punctuation together at both ends of each element.
(markup_template "{" @delimiter "}" @delimiter) @container
; An injected tree starts inside a GTI scope. Account for that outer level
; when the template closes, after the nested pairs have been matched.
(source_file (markup_template "}")) @container
(markup_element
  (markup_start_tag "<" @delimiter (markup_name)? @delimiter ">" @delimiter)
  (markup_end_tag "</" @delimiter (markup_name)? @delimiter ">" @delimiter)) @container
(markup_self_closing_tag "<" @delimiter (markup_name) @delimiter "/>" @delimiter) @container
(markup_expression "{" @delimiter "}" @delimiter) @container
(markup_spread "{" @delimiter "}" @delimiter) @container
