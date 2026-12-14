; inherits: gti

(markup_template "}" @indent.end) @indent.begin
(markup_element (markup_end_tag) @indent.end) @indent.begin
(markup_end_tag) @indent.branch
(markup_start_tag ">" @indent.end) @indent.begin
(markup_self_closing_tag "/>" @indent.end) @indent.begin
