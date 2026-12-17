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

; Other providers use their own installed Tree-sitter language and receive
; only the bytes inside the macro braces.
((macro_invocation
  name: [(identifier) (scoped_identifier)] @_macro
  arguments: [
    (syntax_group) @injection.content
    (macro_argument_list . (syntax_group) @injection.content .)
  ])
  (#gti-embedded? @_macro @injection.content)
  (#gti-language! @_macro)
  (#offset! @injection.content 0 1 0 -1)
  (#set! injection.include-children))
