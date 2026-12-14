; Syntax hints only. Restrict the template parser to markup-shaped groups
; and known spellings. No manifest I/O or macro execution on the typing path.
((macro_invocation
  name: [(identifier) (scoped_identifier)] @_macro
  arguments: [
    (syntax_group . (syntax_token) @_first) @injection.content
    (macro_argument_list . (syntax_group . (syntax_token) @_first) @injection.content .)
  ])
  (#gti-markup? @_macro "view" "eager_view" "glazier::view" "glazier::eager_view")
  (#lua-match? @_first "^<")
  (#set! injection.language "gti_markup")
  (#set! injection.include-children))
