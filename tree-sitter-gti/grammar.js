const PREC = {
  comma: 1,
  assignment: 2,
  conditional: 3,
  logicalOr: 4,
  logicalAnd: 5,
  bitwiseOr: 6,
  bitwiseXor: 7,
  bitwiseAnd: 8,
  equality: 9,
  relational: 10,
  shift: 11,
  additive: 12,
  multiplicative: 13,
  unary: 14,
  postfix: 15,
};

module.exports = grammar({
  name: "gti",

  extras: ($) => [/[ \t]|\r?\n/, $.comment],
  // Matching raw delimiters and template lookahead (src/scanner.c).
  externals: ($) => [$._raw_string_literal, $._markup_question, $._template_eof],
  word: ($) => $.identifier,

  supertypes: ($) => [$.declaration, $.statement, $.expression],

  conflicts: ($) => [
    [$.attributed_function_declaration, $.class_declaration],
    [$.generic_argument_profile_clause, $._base_type],
    [$._base_type, $.range_structured_binding],
    [$.structured_binding_declaration, $.range_structured_binding],
    [$.function_declaration, $.macro_declaration],
    [$.macro_declaration, $._qualified_identifier],
    [$.generic_argument_profile_clause, $.generic_parameter],
    [$.lifetime_parameter_clause, $.generic_parameter],
    [$.generic_argument_profile_clause, $._qualified_identifier],
    [$.extern_c_variable_declaration, $.extern_c_function_prototype],
    [$._base_type, $.numeric_conversion],
    [$.generic_function, $.user_type],
    [$.concept_application, $.generic_function, $.primary_expression],
    [$.concept_application, $.user_type, $.generic_function, $.primary_expression],
    [$.concept_application, $.type_argument_clause],
    [$.user_type, $.primary_expression],
    [$.expression, $.argument_list],
    [$.expression, $.macro_argument_list],
    [$.constraint_predicate, $.expression],
    [$.direct_initializer, $.expression],
    [$.constructor_initializer_argument_list, $.expression],
    [$.constructor_declaration, $._qualified_identifier],
    [$._initializer_element, $.expression],
    [$._expression_not_comma, $._generic_member_function],
    [$._postfix_expression, $._generic_member_function],
    [$._array_extent_expression, $._qualified_identifier],
    [$._qualified_identifier, $.generic_scoped_identifier],
  ],

  rules: {
    source_file: ($) =>
      choice(
        $.markup_template,
        seq(
          optional($._byte_order_mark),
          optional($.module_declaration),
          repeat(choice($.import_declaration, $.declaration)),
        ),
      ),

    _byte_order_mark: () => "\uFEFF",

    // A module header's owner-local name may use `async` in any component;
    // an import path only after its first (see _path_segment).
    module_declaration: ($) =>
      seq(
        optional(choice(
          seq("export", optional($.environment_attribute)),
          seq($.environment_attribute, optional("export")),
        )),
        "module",
        field("name", alias($._module_header_name, $.module_name)),
        ";",
      ),

    import_declaration: ($) =>
      seq(
        optional("export"),
        "import",
        field("path", choice($.module_name, $.string_literal)),
        ";",
      ),

    module_name: ($) => seq($.identifier, repeat(seq(".", $._path_segment))),

    _module_header_name: ($) =>
      seq($._path_segment, repeat(seq(".", $._path_segment))),

    // `async` is a keyword, but an ordinary name as a later path segment: a
    // later module-name component and a name directly after `IDENTIFIER ::`.
    _path_segment: ($) => choice($.identifier, alias("async", $.identifier)),

    export_declaration: ($) => seq("export", $.declaration),

    environment_attribute: ($) =>
      seq("[[", "environment", "(", commaSep1($.string_literal), ")", "]]"),

    attributed_function_declaration: ($) =>
      seq(
        repeat1(field("attributes", $.declared_attribute_list)),
        optional(choice(
          seq("export", optional(field("environment", $.environment_attribute))),
          seq(field("environment", $.environment_attribute), optional("export")),
        )),
        $.function_declaration,
      ),

    environment_declaration: ($) =>
      seq(
        field("attribute", $.environment_attribute),
        optional("export"),
        choice(
          $.namespace_declaration,
          $.class_declaration,
          $.enum_declaration,
          $.type_alias_declaration,
          $.attributed_function_declaration,
          $.function_declaration,
        ),
      ),

    environment_member: ($) =>
      seq(
        field("attribute", $.environment_attribute),
        choice(
          alias($._nested_class_declaration, $.class_declaration),
          $.type_alias_declaration,
          $.method_declaration,
          $.operator_declaration,
        ),
      ),

    declaration: ($) =>
      choice(
        $.export_declaration,
        $.environment_declaration,
        $.attributed_function_declaration,
        $.conditional_declaration,
        $.configuration_directive,
        $.compile_error_directive,
        $.static_assert_declaration,
        $.extern_c_declaration,
        $.namespace_declaration,
        $.namespace_alias_declaration,
        $.using_declaration,
        $.using_directive,
        $.concept_declaration,
        $.conformance_declaration,
        $.type_alias_declaration,
        $.enum_declaration,
        $.class_declaration,
        $.macro_declaration,
        $.function_declaration,
        $.static_variable_declaration,
        $.variable_declaration,
        $.empty_declaration,
      ),

    empty_declaration: () => ";",

    conditional_declaration: ($) =>
      seq(
        $.if_directive,
        repeat($.declaration),
        repeat(seq($.elif_directive, repeat($.declaration))),
        optional(seq($.else_directive, repeat($.declaration))),
        $.endif_directive,
      ),

    conditional_class_members: ($) =>
      seq(
        $.if_directive,
        repeat($._class_member),
        repeat(seq($.elif_directive, repeat($._class_member))),
        optional(seq($.else_directive, repeat($._class_member))),
        $.endif_directive,
      ),

    conditional_mutable_field_group_items: ($) =>
      seq(
        $.if_directive,
        repeat($._mutable_field_group_item),
        repeat(seq($.elif_directive, repeat($._mutable_field_group_item))),
        optional(seq($.else_directive, repeat($._mutable_field_group_item))),
        $.endif_directive,
      ),

    conditional_block_items: ($) =>
      seq(
        $.if_directive,
        repeat($._block_item),
        repeat(seq($.elif_directive, repeat($._block_item))),
        optional(seq($.else_directive, repeat($._block_item))),
        $.endif_directive,
      ),

    if_directive: ($) =>
      choice(
        seq("#if", field("condition", $.compile_condition)),
        seq("#ifdef", field("flag", $.identifier)),
        seq("#ifndef", field("flag", $.identifier)),
      ),
    elif_directive: ($) =>
      seq("#elif", field("condition", $.compile_condition)),
    else_directive: () => "#else",
    endif_directive: () => "#endif",
    configuration_directive: ($) =>
      choice(
        seq("#define", field("flag", $.identifier)),
        seq("#undef", field("flag", $.identifier)),
      ),
    compile_error_directive: ($) =>
      seq("#error", field("message", $.string_literal)),

    static_assert_declaration: ($) =>
      prec.right(
        PREC.assignment + 1,
        seq(
          "static_assert",
          "(",
          field("condition", $._expression_not_comma),
          optional(seq(",", field("message", $.string_literal))),
          ")",
          ";",
        ),
      ),

    extern_c_declaration: ($) =>
      seq(
        "extern",
        field("language", alias('"C"', $.string_literal)),
        "{",
        repeat(field("declaration", choice($.extern_c_function_prototype, $.extern_c_variable_declaration))),
        "}",
      ),

    extern_c_variable_declaration: ($) =>
      seq(
        optional(field("attribute", $.native_link_name_attribute)),
        optional(field("mutable", "mut")),
        field("type", $.type),
        field("name", $.identifier),
        ";",
      ),

    extern_c_function_prototype: ($) =>
      seq(
        repeat(
          field(
            "attribute",
            choice($.native_c_array_attribute, $.native_link_name_attribute),
          ),
        ),
        field("return_type", $.type),
        field("name", $.identifier),
        field("parameters", $.parameter_clause),
        ";",
      ),

    compile_condition: ($) =>
      choice(
        prec.left(
          1,
          seq(
            field("left", $.compile_condition),
            field("operator", "||"),
            field("right", $.compile_condition),
          ),
        ),
        prec.left(
          2,
          seq(
            field("left", $.compile_condition),
            field("operator", "&&"),
            field("right", $.compile_condition),
          ),
        ),
        prec(3, seq(field("operator", "!"), $.compile_condition)),
        $.defined_condition,
        $.target_condition,
        $.build_condition,
        seq("(", $.compile_condition, ")"),
      ),

    defined_condition: ($) =>
      seq("defined", "(", field("flag", $.identifier), ")"),

    build_condition: ($) =>
      seq(
        "build",
        ".",
        choice(
          field("property", choice("debug", "release", "debug_info", "test")),
          seq(
            field("property", "profile"),
            field("operator", choice("==", "!=")),
            field("value", $.string_literal),
          ),
          seq(
            field("property", "optimization"),
            field("operator", choice("==", "!=")),
            field("value", $.integer_literal),
          ),
        ),
      ),

    target_condition: ($) =>
      seq(
        "target",
        ".",
        field("property", choice("os", "vendor", "arch")),
        field("operator", choice("==", "!=")),
        field("value", $.string_literal),
      ),

    namespace_declaration: ($) =>
      seq(
        "namespace",
        field("name", $.identifier),
        repeat(seq("::", field("name", $._path_segment))),
        field("body", $.namespace_body),
      ),

    namespace_alias_declaration: ($) =>
      seq(
        "namespace",
        field("name", $.identifier),
        "=",
        field("target", $._qualified_identifier),
        ";",
      ),

    using_declaration: ($) =>
      seq("using", field("target", choice($.scoped_identifier, $.using_group)), ";"),

    using_group: ($) =>
      seq(
        field("scope", choice($.identifier, $.scoped_identifier)),
        "::",
        "{",
        commaSep1(field("member", $._path_segment)),
        optional(","),
        "}",
      ),

    using_directive: ($) =>
      seq("using", "namespace", field("target", $._qualified_identifier), ";"),

    type_alias_declaration: ($) =>
      prec(
        1,
        seq(
          "using",
          field("name", $.identifier),
          optional(field("type_parameters", $.generic_parameter_clause)),
          "=",
          optional("mut"),
          field("target", $.type),
          ";",
        ),
      ),

    enum_declaration: ($) =>
      seq(
        "enum",
        optional("class"),
        field("name", $.identifier),
        optional(field("type_parameters", $.generic_parameter_clause)),
        optional(seq(":", field("underlying_type", $.type))),
        "{",
        repeat(seq($.enumerator, ",")),
        optional($.enumerator),
        "}",
        ";",
      ),

    enumerator: ($) =>
      prec(
        1,
        seq(
          field("name", $.identifier),
          optional(field("payload", $.parameter_clause)),
          optional(seq("=", field("value", $._expression_not_comma))),
        ),
      ),

    namespace_body: ($) => seq("{", repeat($.declaration), "}"),

    runtime_binding: ($) =>
      seq("@", "runtime", "(", field("service", $.string_literal), ")"),

    compiler_constraint_binding: ($) =>
      seq(
        "@",
        "compiler_constraint",
        "(",
        field("capability", $.string_literal),
        ")",
      ),

    compiler_type_binding: ($) =>
      seq("@", "compiler_type", "(", field("binding", $.string_literal), ")"),

    concept_declaration: ($) =>
      choice(
        seq(
          field("binding", $.compiler_constraint_binding),
          "concept",
          field("name", $.identifier),
          "<",
          commaSep1(field("parameter", choice($.identifier, $.lifetime_parameter))),
          ">",
          ";",
        ),
        seq(
          optional(field("attribute", $.concept_attribute)),
          "concept",
          field("name", $.identifier),
          "<",
          commaSep1(field("parameter", choice($.identifier, $.lifetime_parameter))),
          ">",
          "=",
          field("requirements", $.constraint_expression),
          ";",
        ),
        seq(
          optional(field("attribute", $.concept_attribute)),
          "concept",
          field("name", $.identifier),
          "<",
          commaSep1(field("parameter", choice($.identifier, $.lifetime_parameter))),
          ">",
          field("body", $.concept_body),
          ";",
        ),
      ),

    // `[[unsatisfied("text")]]`: what satisfies the concept, reported with
    // each unsatisfied requirement on it.
    concept_attribute: ($) =>
      seq(
        "[[",
        field("attribute", alias("unsatisfied", $.identifier)),
        "(",
        field("explanation", $.string_literal),
        ")",
        "]]",
      ),

    concept_body: ($) =>
      seq(
        "{",
        repeat(choice($.associated_type_declaration, $.function_declaration)),
        "}",
      ),

    associated_type_declaration: ($) =>
      seq("typename", field("name", $.identifier),
          optional(field("type_parameters", $.generic_parameter_clause)), ";"),

    conformance_declaration: ($) =>
      seq(
        "for",
        optional(field("type_parameters", $.generic_parameter_clause)),
        "concept",
        field("concept", $.concept_application),
        optional(field("requirements", $.requires_clause)),
        field("body", $.conformance_body),
        ";",
      ),

    conformance_body: ($) =>
      seq(
        "{",
        repeat(choice($.type_alias_declaration, $.function_declaration)),
        "}",
      ),

    concept_application: ($) =>
      seq(
        field("name", $._qualified_identifier),
        "<",
        commaSep1(field("argument", choice($.type, $.lifetime_constant))),
        ">",
      ),

    constraint_expression: ($) =>
      choice(
        $.concept_application,
        $.constraint_predicate,
        $.member_requirement_expression,
        seq("(", $.constraint_expression, ")"),
        prec.left(
          2,
          seq(
            field("left", $.constraint_expression),
            field("operator", choice("&&", "and")),
            field("right", $.constraint_expression),
          ),
        ),
        prec.left(
          1,
          seq(
            field("left", $.constraint_expression),
            field("operator", choice("||", "or")),
            field("right", $.constraint_expression),
          ),
        ),
      ),

    constraint_predicate: ($) =>
      prec(1, seq(
        field("name", $._qualified_identifier),
        "<", commaSep1(field("argument", choice($.type, $.lifetime_constant))), ">",
        "(", optional(commaSep1($._expression_not_comma)), ")",
      )),

    requires_clause: ($) =>
      seq(
        "requires",
        field("requirements", $.constraint_expression),
      ),

    class_declaration: ($) =>
      classDeclaration($, choice("class", "struct", "interface", "union")),

    _nested_class_declaration: ($) =>
      classDeclaration($, choice("class", "struct")),

    class_attribute_list: ($) =>
      seq(
        "[[",
        $._class_attribute,
        repeat(seq(",", $._class_attribute)),
        "]]",
      ),

    // `[[ns::name(arguments)]]`: a declared attribute names an `[[attribute]]`
    // struct by qualified name and initializes its fields positionally or by
    // designator with constant expressions.
    declared_attribute_list: ($) =>
      seq(
        "[[",
        $.declared_attribute,
        repeat(seq(",", $.declared_attribute)),
        "]]",
      ),

    declared_attribute: ($) =>
      seq(
        field("name", $.scoped_identifier),
        optional(
          seq(
            "(",
            optional(
              choice(
                commaSep1($.designated_initializer),
                commaSep1($.expression),
              ),
            ),
            ")",
          ),
        ),
      ),

    attributed_field_declaration: ($) =>
      seq(
        field("attributes", $.declared_attribute_list),
        choice($.variable_declaration, $.static_variable_declaration),
      ),

    _class_attribute: ($) => seq(
      field("attribute", $.identifier),
      optional(seq(
        "(",
        choice(field("capability_parameter", $.identifier),
               field("capability_predicate", $.constraint_expression)),
        ")",
      )),
    ),

    native_c_array_attribute: ($) =>
      seq(
        "[[",
        field("attribute", alias("c_array", $.identifier)),
        "(",
        field("count", $.identifier),
        ")",
        "]]",
      ),

    native_link_name_attribute: ($) =>
      seq(
        "[[",
        field("attribute", alias("link_name", $.identifier)),
        "(",
        field("symbol", $.string_literal),
        ")",
        "]]",
      ),

    base_clause: ($) => seq(":", commaSep1($.base_specifier)),

    base_specifier: ($) =>
      seq(
        optional(field("access", choice("public", "private", "protected"))),
        field("type", $._base_type),
      ),

    class_body: ($) => seq("{", repeat($._class_member), "}"),

    _class_member: ($) =>
      choice(
        $.conditional_class_members,
        $.environment_member,
        $.configuration_directive,
        $.compile_error_directive,
        $.static_assert_declaration,
        $.type_alias_declaration,
        alias($._nested_class_declaration, $.class_declaration),
        $.mutable_field_group,
        $.access_specifier,
        $.constructor_declaration,
        $.destructor_declaration,
        $.operator_declaration,
        $.method_declaration,
        $.static_variable_declaration,
        $.variable_declaration,
        $.attributed_field_declaration,
        $.empty_declaration,
      ),

    mutable_field_group: ($) =>
      seq("mut", "{", repeat($._mutable_field_group_item), "}"),

    _mutable_field_group_item: ($) =>
      choice(
        $.conditional_mutable_field_group_items,
        $.configuration_directive,
        $.compile_error_directive,
        $.grouped_field_declaration,
        $.empty_declaration,
      ),

    grouped_field_declaration: ($) =>
      seq(
        field("type", $.type),
        field("name", $.identifier),
        repeat(field("extent", $.array_extent)),
        optional(
          choice(
            seq("=", field("value", $.initializer_expression)),
            field("value", $.direct_initializer),
          ),
        ),
        ";",
      ),

    access_specifier: () => seq(choice("public", "private", "protected"), ":"),

    constructor_declaration: ($) =>
      seq(
        repeat(field("attribute", $.function_contract_attribute)),
        optional(field("implicit", "implicit")),
        optional(field("unsafe", "unsafe")),
        optional(choice("constexpr", "consteval")),
        field("name", $.identifier),
        optional(field("type_parameters", $.generic_parameter_clause)),
        field("parameters", $.parameter_clause),
        optional(field("constraints", $.requires_clause)),
        optional(field("initializers", $.constructor_initializer_list)),
        choice(
          field("body", $.block),
          field("specifier", $.special_member_specifier),
        ),
      ),

    special_member_specifier: () =>
      seq("=", field("policy", choice("default", "delete")), ";"),

    constructor_initializer_list: ($) =>
      seq(":", commaSep1($.constructor_initializer)),

    constructor_initializer: ($) =>
      seq(
        field("target", $._base_type),
        field("arguments", $.constructor_initializer_argument_list),
      ),

    constructor_initializer_argument_list: ($) =>
      seq(
        "(",
        optional(
          choice(
            $.pack_expansion,
            seq(
              commaSep1(choice($._expression_not_comma, $.array_initializer)),
              optional(seq(",", $.pack_expansion)),
            ),
          ),
        ),
        ")",
      ),

    destructor_declaration: ($) =>
      seq(
        repeat(field("attribute", $.function_contract_attribute)),
        "~",
        field("name", $.identifier),
        "(",
        ")",
        choice(
          field("body", $.block),
          field("specifier", $.special_member_specifier),
        ),
      ),

    method_declaration: ($) =>
      seq(
        repeat(field("attribute", $.function_contract_attribute)),
        optional(field("unsafe", "unsafe")),
        optional(field("virtual", "virtual")),
        optional(field("storage", "static")),
        optional(field("constant", choice("constexpr", "consteval"))),
        optional(field("async", "async")),
        optional(field("return_mutable", "mut")),
        $._method_declaration_body,
      ),

    _method_declaration_body: ($) =>
      seq(
        field("return_type", $.type),
        field("name", $.identifier),
        optional(field("type_parameters", $.generic_parameter_clause)),
        field("parameters", $.parameter_clause),
        optional(choice(field("mutable", "mut"), field("consuming", "&&"))),
        optional(field("constraints", $.requires_clause)),
        optional(field("override", "override")),
        choice(field("body", $.block), $.pure_specifier, ";"),
      ),

    operator_declaration: ($) =>
      choice(
        seq(
          repeat(field("attribute", $.function_contract_attribute)),
          optional(field("virtual", "virtual")),
          optional(field("constant", choice("constexpr", "consteval"))),
          optional(field("return_mutable", "mut")),
          $._operator_declaration_body,
        ),
        // A conversion operator: `operator Target()`, explicit unless
        // declared `implicit`.
        seq(
          optional(field("implicit", "implicit")),
          optional(field("virtual", "virtual")),
          optional(field("constant", choice("constexpr", "consteval"))),
          "operator",
          // The parameter clause follows, so `bool()` is not a signature.
          field("conversion_type", $._non_function_type),
          field("parameters", $.parameter_clause),
          optional(
            choice(field("mutable", "mut"), field("consuming", "&&")),
          ),
          optional(field("constraints", $.requires_clause)),
          optional(field("override", "override")),
          choice(field("body", $.block), $.pure_specifier, ";"),
        ),
      ),

    _operator_declaration_body: ($) =>
      choice(
        seq(
          field("return_type", $.type),
          "operator",
          field("operator", seq("(", ")")),
          optional(field("type_parameters", $.lifetime_parameter_clause)),
          field("parameters", $.parameter_clause),
          optional(
            choice(field("mutable", "mut"), field("consuming", "&&")),
          ),
          optional(field("constraints", $.requires_clause)),
          optional(field("override", "override")),
          choice(field("body", $.block), $.pure_specifier, ";"),
        ),
        seq(
          field("return_type", $.type),
          "operator",
          field(
            "operator",
            choice(
              "*",
              "->",
              "++",
              "--",
              "=",
              "+",
              "-",
              "/",
              "%",
              "+=",
              "-=",
              "*=",
              "/=",
              "%=",
              "~",
              "&",
              "|",
              "^",
              "<<",
              ">>",
              "&=",
              "|=",
              "^=",
              "<<=",
              ">>=",
              seq("[", "]"),
              "==",
              "!=",
              "<",
              "<=",
              ">",
              ">=",
            ),
          ),
          optional(field("type_parameters", $.lifetime_parameter_clause)),
          field("parameters", $.parameter_clause),
          optional(choice(field("mutable", "mut"), field("consuming", "&&"))),
          optional(field("constraints", $.requires_clause)),
          optional(field("override", "override")),
          choice(field("body", $.block), $.pure_specifier, ";"),
        ),
      ),

    pure_specifier: ($) => seq("=", field("value", $.integer_literal), ";"),

    function_declaration: ($) =>
      seq(
        repeat(
          field(
            "attribute",
            choice(
              $.native_c_array_attribute,
              $.native_link_name_attribute,
              $.function_contract_attribute,
            ),
          ),
        ),
        optional(field("binding", $.runtime_binding)),
        optional(field("unsafe", "unsafe")),
        optional(field("virtual", "virtual")),
        optional(field("storage", "static")),
        optional(field("constant", choice("constexpr", "consteval"))),
        optional(field("async", "async")),
        optional(field("return_mutable", "mut")),
        $._function_declaration_body,
      ),

    macro_declaration: ($) =>
      seq(
        repeat(field("attribute", $.function_contract_attribute)),
        "#macro",
        optional(seq("(", field("mode", "proc"), ")")),
        optional(field("return_type", $.type)),
        field("name", $.identifier),
        optional(field("type_parameters", $.generic_parameter_clause)),
        field("parameters", $.parameter_clause),
        optional(field("constraints", $.requires_clause)),
        field("body", $.block),
      ),

    _test_attribute: ($) => seq("test", optional(seq(
      "(", field("case_name", $.string_literal),
      repeat(seq(",", $.initializer_expression)), ")",
    ))),

    function_contract_attribute: ($) =>
      seq(
        "[[",
        choice($._test_attribute, "noreturn", "track_caller", "discardable", "thread_confined_callback", "inline", "cold", "noinline", $._unborrowed_attribute),
        repeat(seq(",", choice($._test_attribute, "noreturn", "track_caller", "discardable", "thread_confined_callback", "inline", "cold", "noinline", $._unborrowed_attribute))),
        "]]",
      ),

    // `[[unborrowed(task)]]`: the argument for this parameter borrows nothing.
    _unborrowed_attribute: ($) =>
      seq("unborrowed", "(", field("parameter", $.identifier), ")"),

    _function_declaration_body: ($) =>
      seq(
        field("return_type", $.type),
        field("name", choice($._qualified_identifier, $.generic_scoped_identifier)),
        optional(field("type_parameters", $.generic_parameter_clause)),
        field("parameters", $.parameter_clause),
        optional(choice(field("mutable", "mut"), field("consuming", "&&"))),
        optional(field("constraints", $.requires_clause)),
        optional(field("override", "override")),
        choice(field("body", $.block), $.pure_specifier, ";"),
      ),

    generic_parameter_clause: ($) =>
      seq("<", commaSep1($.generic_parameter), ">"),

    generic_signature_pattern_clause: ($) =>
      seq(
        "<",
        optional("mut"),
        field("pattern", $.function_signature),
        repeat(seq(",", field("pattern", $.type))),
        repeat(seq(",", field("lifetime_parameter", $.lifetime_parameter))),
        ">",
      ),

    generic_argument_profile_clause: ($) =>
      seq(
        "<",
        repeat(seq(field("pattern", $.identifier), ",")),
        field("pattern", choice(
          "void",
          seq(optional("mut"), choice($.identifier, $.primitive_type),
              $.reference_declarator),
        )),
        repeat(seq(",", field("pattern", $.type))),
        repeat(seq(",", field("lifetime_parameter", $.lifetime_parameter))),
        ">",
      ),

    lifetime_parameter: ($) =>
      seq("lifetime", field("name", $.identifier)),

    lifetime_constant: () => choice("_", "static", "this"),

    lifetime_parameter_clause: ($) =>
      seq("<", commaSep1($.lifetime_parameter), ">"),

    lifetime_argument: ($) =>
      choice($.identifier, $.lifetime_constant),

    generic_parameter: ($) =>
      choice(
        $.lifetime_parameter,
        seq(
          field("constraint", $._qualified_identifier),
          field("name", $.identifier),
          optional(field("pack", "...")),
          optional(seq("=", field("default_type", $.type))),
        ),
        seq(
          field("name", $.identifier),
          optional(field("pack", "...")),
          optional(seq("=", field("default_type", $.type))),
        ),
        seq(
          field("value_type", choice("uint64_t", "uint64")),
          field("name", $.identifier),
          optional(
            seq(
              "=",
              field("default_value", $._array_extent_expression),
            ),
          ),
        ),
      ),

    parameter_clause: ($) => seq("(", optional(commaSep1($.parameter)), ")"),

    parameter: ($) =>
      prec(
        1,
        seq(
          optional(field("mutable", "mut")),
          field("type", $.type),
          optional(field("pack", "...")),
          optional(field("name", $.identifier)),
          repeat(field("extent", $.array_extent)),
          optional(seq("=", field("default", $._expression_not_comma))),
        ),
      ),

    variable_declaration: ($) =>
      seq(
        optional(field("thread_storage", "thread_local")),
        optional(field("constant", "constexpr")),
        $._variable_declaration_body,
      ),

    static_variable_declaration: ($) =>
      seq(
        choice(
          seq(field("storage", "static"), optional(field("thread_storage", "thread_local"))),
          seq(field("thread_storage", "thread_local"), field("storage", "static")),
        ),
        optional(field("constant", "constexpr")),
        $._variable_declaration_body,
      ),

    _variable_declaration_body: ($) =>
      seq(
        optional(field("mutable", "mut")),
        field("type", $.type),
        field("name", $.identifier),
        repeat(field("extent", $.array_extent)),
        optional(
          choice(
            seq("=", field("value", $.initializer_expression)),
            field("value", $.direct_initializer),
          ),
        ),
        ";",
      ),

    type: ($) => prec.right(choice(
      $._non_function_type, $.function_signature, $.quantified_function_type,
    )),

    quantified_function_type: ($) =>
      seq("for", field("lifetimes", $.lifetime_parameter_clause),
          field("signature", $.function_signature)),

    function_signature: ($) =>
      prec.right(
        seq(
          field("return_type", $._non_function_type),
          "(",
          optional(commaSep1(seq(optional("mut"), field("parameter", $.type), optional("...")))),
          ")",
          optional(field("receiver_qualifier", choice("mut", "&&"))),
        ),
      ),

    _non_function_type: ($) =>
      prec.right(
        choice(
          seq(
            field("pointee_const", "const"),
            $._base_type,
            field("pointer", $.pointer_declarator),
            repeat($.array_extent),
            optional(field("reference", $.reference_declarator)),
          ),
          seq(
            $._base_type,
            optional(field("pointer", $.pointer_declarator)),
            repeat($.array_extent),
            optional(field("reference", $.reference_declarator)),
          ),
        ),
      ),

    pointer_declarator: () =>
      prec.right(seq("*", repeat(seq(optional("const"), "*")))),

    reference_declarator: ($) =>
      seq(choice("&", "&&"), optional(seq(
        "<", field("lifetime", $.lifetime_argument), ">",
      ))),

    _base_type: ($) =>
      choice(
        $.primitive_type,
        $.native_function_type,
        $.user_type,
        "auto",
        "nullptr_t",
        "void",
      ),

    primitive_type: () =>
      choice(
        "int",
        "int8_t",
        "int16_t",
        "int32_t",
        "int64_t",
        "int8",
        "int16",
        "int32",
        "int64",
        "uint",
        "uint8_t",
        "uint16_t",
        "uint32_t",
        "uint64_t",
        "uint8",
        "uint16",
        "uint32",
        "uint64",
        "float",
        "double",
        "bool",
        "char",
      ),

    native_function_type: ($) =>
      seq(
        "(",
        optional(commaSep1(field("parameter", $.type))),
        ")",
        "->",
        field("return_type", $.type),
      ),

    user_type: ($) =>
      prec.dynamic(1, seq(
        field("name", $._qualified_identifier),
        optional(seq(
          field("arguments", $.type_argument_clause),
          repeat(seq(
            "::", field("name", $.identifier),
            optional(field("arguments", $.type_argument_clause)),
          )),
        )),
      )),

    type_argument_clause: ($) =>
      seq(
        "<",
        optional(
          commaSep1(
            choice(
              seq(optional("mut"), $.type, optional("...")),
              $.lifetime_constant,
              $.integer_literal,
              $.array_extent_parenthesized_expression,
              $.array_extent_binary_expression,
            ),
          ),
        ),
        ">",
      ),

    array_extent: ($) =>
      seq("[", field("size", $._array_extent_expression), "]"),

    _array_extent_expression: ($) =>
      choice(
        $.integer_literal,
        $.identifier,
        $.array_extent_parenthesized_expression,
        $.array_extent_binary_expression,
      ),

    array_extent_parenthesized_expression: ($) =>
      seq("(", $._array_extent_expression, ")"),

    array_extent_binary_expression: ($) =>
      choice(
        ...[
          [choice("+", "-"), PREC.additive],
          [choice("*", "/", "%"), PREC.multiplicative],
        ].map(([operator, precedence]) =>
          prec.left(
            precedence,
            seq(
              field("left", $._array_extent_expression),
              field("operator", operator),
              field("right", $._array_extent_expression),
            ),
          ),
        ),
      ),

    block: ($) => seq("{", repeat($._block_item), "}"),

    _block_item: ($) =>
      choice(
        $.conditional_block_items,
        $.configuration_directive,
        $.compile_error_directive,
        $.using_declaration,
        $.using_directive,
        $.static_assert_declaration,
        $.structured_binding_declaration,
        $.variable_declaration,
        $.static_variable_declaration,
        $.statement,
      ),

    structured_binding_declaration: ($) =>
      prec(
        1,
        seq(
          "auto",
          "[",
          field("binding", $.identifier),
          repeat(seq(",", field("binding", $.identifier))),
          "]",
          "=",
          field("value", $.initializer_expression),
          ";",
        ),
      ),

    statement: ($) =>
      choice(
        $.block,
        $.if_statement,
        $.unsafe_statement,
        $.while_statement,
        $.for_statement,
        $.constexpr_for_statement,
        $.switch_statement,
        $.break_statement,
        $.continue_statement,
        $.return_statement,
        $.discarded_expression_statement,
        $.expression_statement,
        $.do_while_statement,
      ),

    unsafe_statement: ($) => seq("unsafe", field("body", $.block)),

    if_statement: ($) =>
      prec.right(
        seq(
          "if",
          choice(
            seq(optional(field("constant", "constexpr")), "(",
                optional(field("initializer", $._init_statement)),
                field("condition", $.expression)),
            seq("(", "case", field("pattern", $.call_expression), "=",
                field("value", $.expression)),
          ),
          ")",
          field("consequence", $.statement),
          optional(seq("else", field("alternative", $.statement))),
        ),
      ),

    while_statement: ($) =>
      seq(
        "while",
        "(",
        field("condition", $.expression),
        ")",
        field("body", $.statement),
      ),

    for_statement: ($) =>
      seq(
        "for",
        "(",
        choice(
          seq(
            field("initializer", $._init_statement),
            choice(
              seq(
                optional(field("condition", $.expression)),
                ";",
                optional(field("update", $.expression)),
              ),
              $._range_for_tail,
            ),
          ),
          $._range_for_tail,
        ),
        ")",
        field("body", $.statement),
      ),

    _range_for_tail: ($) =>
      seq(
        field("binding", choice($.range_for_declaration, $.range_structured_binding)),
        ":",
        field("range", $.expression),
      ),

    // A C++17/C++20 init statement before an if condition, a switch value or
    // a range-for binding.
    _init_statement: ($) =>
      choice(
        $.variable_declaration,
        $.static_variable_declaration,
        $.structured_binding_declaration,
        $.expression_statement,
      ),

    constexpr_for_statement: ($) =>
      seq(
        "constexpr",
        "for",
        "(",
        field("binding", $.range_for_declaration),
        ":",
        field("sequence", $.expression),
        ")",
        field("body", $.statement),
      ),

    range_structured_binding: ($) =>
      seq(
        choice(seq("auto", optional("&")), seq(field("mutable", "mut"), "auto", "&")),
        "[",
        field("name", $.identifier),
        repeat(seq(",", field("name", $.identifier))),
        "]",
      ),

    range_for_declaration: ($) =>
      seq(
        optional(field("mutable", "mut")),
        field("type", $.type),
        field("name", $.identifier),
        repeat(field("extent", $.array_extent)),
      ),

    switch_statement: ($) =>
      seq(
        "switch",
        "(",
        optional(field("initializer", $._init_statement)),
        field("value", $.expression),
        ")",
        field("body", $.switch_body),
      ),

    switch_body: ($) =>
      seq(
        "{",
        repeat(choice($.case_label, $.default_label, $._block_item)),
        "}",
      ),

    case_label: ($) =>
      seq("case", field("value", $._expression_not_comma), ":"),

    default_label: () => seq("default", ":"),

    break_statement: () => seq("break", ";"),
    continue_statement: () => seq("continue", ";"),

    return_statement: ($) =>
      seq("return", optional(field("value", $.initializer_expression)), ";"),

    discarded_expression_statement: ($) =>
      seq("[[", "discard", "]]", field("value", $.expression), ";"),

    expression_statement: ($) => seq(optional($.expression), ";"),

    initializer_expression: ($) => choice($.expression, $.array_initializer),

    direct_initializer: ($) =>
      seq(
        "{",
        optional(seq(choice(commaSep1($._expression_not_comma),
                            commaSep1($.designated_initializer)), optional(","))),
        "}",
      ),

    designated_initializer: ($) =>
      seq(".", field("field", $.identifier), "=",
          field("value", $._initializer_element)),

    array_initializer: ($) =>
      seq(
        "{",
        optional(seq(choice(commaSep1($._initializer_element),
                            commaSep1($.designated_initializer)), optional(","))),
        "}",
      ),

    _initializer_element: ($) =>
      choice($._expression_not_comma, $.array_initializer),

    expression: ($) => choice($.comma_expression, $._expression_not_comma),

    _expression_not_comma: ($) =>
      choice(
        $.assignment_expression,
        $.conditional_expression,
        nonAssignmentExpression($),
      ),

    comma_expression: ($) =>
      prec.left(
        PREC.comma,
        seq(field("left", $.expression), ",", field("right", $.expression)),
      ),

    assignment_expression: ($) =>
      prec.right(
        PREC.assignment,
        seq(
          field("left", nonAssignmentExpression($)),
          field(
            "operator",
            choice(
              "=",
              "+=",
              "-=",
              "*=",
              "/=",
              "%=",
              "&=",
              "|=",
              "^=",
              "<<=",
              ">>=",
            ),
          ),
          field("right", $.initializer_expression),
        ),
      ),

    binary_expression: ($) => {
      const operators = [
        [choice("or", "||"), PREC.logicalOr],
        [choice("and", "&&"), PREC.logicalAnd],
        ["|", PREC.bitwiseOr],
        ["^", PREC.bitwiseXor],
        ["&", PREC.bitwiseAnd],
        [choice("==", "!="), PREC.equality],
        [choice("<", "<=", ">", ">="), PREC.relational],
        [choice("<<", ">>"), PREC.shift],
        [choice("+", "-"), PREC.additive],
        [choice("*", "/", "%"), PREC.multiplicative],
      ];
      return choice(
        ...operators.map(([operator, precedence]) =>
          prec.left(
            precedence,
            seq(
              field("left", $.expression),
              field("operator", operator),
              field("right", $.expression),
            ),
          ),
        ),
      );
    },

    unary_expression: ($) =>
      prec.right(
        PREC.unary,
        seq(
          field(
            "operator",
            choice("!", "+", "-", "*", "&", "~", "++", "--", "?", "await"),
          ),
          field(
            "argument",
            choice($.unary_expression, $._postfix_expression),
          ),
        ),
      ),

    call_expression: ($) =>
      choice(
        prec.dynamic(
          1,
          seq(
            field(
              "function",
              alias($._generic_member_function, $.generic_function),
            ),
            field("arguments", $.argument_list),
          ),
        ),
        prec(
          PREC.postfix,
          seq(
            field(
              "function",
              choice(prec.dynamic(1, $.generic_function), $._postfix_expression),
            ),
            field("arguments", $.argument_list),
          ),
        ),
      ),

    _generic_member_function: ($) =>
      seq(
        field("name", $.member_expression),
        field("type_arguments", $.type_argument_clause),
      ),

    argument_list: ($) =>
      seq(
        "(",
        optional(
          choice(
            $.pack_expansion,
            seq(
              commaSep1(choice($._expression_not_comma, $.array_initializer,
                               $.payload_reference_pattern)),
              optional(seq(",", $.pack_expansion)),
            ),
          ),
        ),
        ")",
      ),

    macro_invocation: ($) => prec(PREC.postfix, seq(
      field("name", choice($._qualified_identifier, $.generic_function)), "!",
      field("arguments", choice($.macro_argument_list, $.syntax_group)))),
    // Braced macro input is structurally opaque until declaration resolution.
    // Other typed arguments retain normal expression nodes for editor queries.
    macro_argument_list: ($) => seq("(", optional(choice(
      $.pack_expansion,
      seq(commaSep1(choice($.syntax_group, $._expression_not_comma,
                           $.payload_reference_pattern)),
          optional(seq(",", $.pack_expansion))))), ")"),
    // Lexical nesting only; the macro library owns its input grammar.
    syntax_group: ($) =>
      choice(
        seq("{", repeat($._syntax_item), "}"),
        seq("{", $._markup_input, choice("}", $._template_eof)),
      ),

    // Keep the host boundary even when prose contains apostrophes, //,
    // unbalanced parentheses or escapes. Interpolations remain token groups.
    _markup_input: ($) =>
      seq(
        alias(token(prec(1, /<[A-Za-z_>][^\s{}"\\]*/)), $.syntax_token),
        repeat(choice(
          $.string_literal,
          $.syntax_group,
          alias($._unfinished_attribute, $.syntax_token),
          alias($._markup_word, $.syntax_token),
        )),
      ),
    _unfinished_attribute: () => token(prec(-2, /"[^"{}\r\n]*/)),
    _markup_word: () => markupWord(/[^\s{}"\\]+/),

    // The editor can reparse an entire braced macro argument as a template.
    // This start shape is disjoint from a GTI compilation unit. The host's
    // ordinary expression grammar also handles all nested GTI in this mode.
    markup_template: ($) => seq("{", $.markup_element, "}"),

    markup_element: ($) =>
      choice(
        $.markup_self_closing_tag,
        seq(
          $.markup_start_tag,
          repeat(choice($.markup_element, $.markup_expression,
                        $.markup_text, $.string_literal)),
          $.markup_end_tag,
        ),
      ),

    markup_start_tag: ($) => seq("<", optional($._markup_head), ">"),
    markup_end_tag: ($) => seq("</", optional($.markup_name), ">"),
    markup_self_closing_tag: ($) => seq("<", $._markup_head, "/>"),
    _markup_head: ($) =>
      seq($.markup_name, repeat(choice($.markup_attribute, $.markup_spread))),
    markup_name: () =>
      /[A-Za-z_][A-Za-z_0-9-]*(::[A-Za-z_][A-Za-z_0-9-]*)*/,
    markup_attribute: ($) =>
      seq(
        field("name", $.markup_attribute_name),
        optional(seq("=", choice(
          $.string_literal, $.markup_expression,
          alias($._unfinished_attribute, $.string_literal),
        ))),
      ),
    markup_attribute_name: () => /[A-Za-z_][A-Za-z_0-9-]*/,
    markup_spread: ($) => seq("{", "...", $.expression, "}"),
    markup_expression: ($) =>
      seq("{", optional(choice($.expression, $.markup_conditional)), "}"),
    markup_conditional: ($) =>
      prec.right(PREC.conditional,
        seq($.expression, alias($._markup_question, "?"),
            $.markup_element, ":", $.markup_element)),
    // In prose, URLs and apostrophes are text. Quoted literals and escapes
    // shield their delimiters. Keep ordinary GTI comments inside expressions.
    markup_text: () => markupWord(/[^<{}"\\\s]+/),

    _syntax_item: ($) => choice(
      $.syntax_group,
      seq("(", repeat($._syntax_item), ")"),
      seq("[", repeat($._syntax_item), "]"),
      $.string_literal, $.character_literal,
      alias(token(prec(-1, /[^\s{}()\[\]"']+/)), $.syntax_token),
    ),

    payload_reference_pattern: ($) =>
      seq(optional(field("mutable", "mut")), "auto", "&",
          field("name", $.identifier)),

    pack_expansion: ($) =>
      seq(field("name", $.identifier), field("operator", "...")),

    pack_fold_expression: ($) =>
      prec(
        PREC.postfix,
        seq(
          "(",
          field("pattern", $.call_expression),
          field("operator", ","),
          field("ellipsis", "..."),
          ")",
        ),
      ),

    member_expression: ($) =>
      prec.left(
        PREC.postfix,
        seq(
          field("object", $._postfix_expression),
          field("operator", choice(".", "->")),
          field("member", $.identifier),
        ),
      ),

    index_expression: ($) =>
      prec.left(
        PREC.postfix,
        seq(
          field("value", $._postfix_expression),
          "[",
          field("index", $.expression),
          "]",
        ),
      ),

    update_expression: ($) =>
      prec.left(
        PREC.postfix,
        seq(
          field("argument", $._postfix_expression),
          field("operator", choice("++", "--")),
        ),
      ),

    _postfix_expression: ($) =>
      choice(
        $.macro_invocation,
        $.call_expression,
        $.member_expression,
        $.index_expression,
        $.concept_application,
        $.primary_expression,
      ),

    lambda_expression: ($) =>
      seq(
        optional(field("async", "async")),
        field("captures", $.lambda_capture_list),
        field("parameters", alias($.lambda_parameter_clause, $.parameter_clause)),
        optional(seq("->", optional("mut"), field("return_type", $.type))),
        field("body", $.block),
      ),

    lambda_parameter_clause: ($) =>
      seq("(", optional(commaSep1(choice(
        $.parameter,
        alias($.inferred_lambda_parameter, $.parameter),
      ))), ")"),

    inferred_lambda_parameter: ($) =>
      prec(2, seq(optional(field("mutable", "mut")), optional("&"),
                  field("name", $.identifier))),

    lambda_capture_list: ($) =>
      seq("[", optional(commaSep1($.lambda_capture)), "]"),

    lambda_capture: ($) =>
      prec(
        1,
        choice(
          seq(
            optional(field("mutable", "mut")),
            field("name", $.identifier),
            optional(seq("=", field("initializer", $._expression_not_comma))),
          ),
          seq(optional(field("mutable", "mut")), "&", field("name", choice($.identifier, "this"))),
        ),
      ),

    generic_function: ($) =>
      seq(
        field("name", $._qualified_identifier),
        field("type_arguments", $.type_argument_clause),
      ),

    primary_expression: ($) =>
      choice(
        $.generic_scoped_identifier,
        $.literal,
        $._qualified_identifier,
        $.numeric_conversion,
        $.lambda_expression,
        $.layout_query_expression,
        $.member_requirement_expression,
        $.this_expression,
        $.nullptr_literal,
        $.pack_fold_expression,
        $.parenthesized_expression,
        $.unsafe_expression,
      ),

    parenthesized_expression: ($) => seq("(", $.expression, ")"),

    unsafe_expression: ($) =>
      seq("unsafe", "{", field("value", $.expression), "}"),

    numeric_conversion: ($) =>
      seq(
        field("type", $.primitive_type),
        "(",
        field("value", $._expression_not_comma),
        ")",
      ),

    member_requirement_expression: ($) =>
      seq(
        "requires",
        optional(seq("(", optional(seq(
          optional("mut"), field("receiver_type", $.type), field("binding", $.identifier),
          repeat(seq(",", optional("mut"), field("parameter_type", $.type), field("parameter", $.identifier))),
        )), ")")),
        "{", repeat1(seq(
          optional(field("unsafe", "unsafe")), choice(seq(
            "{", field("expression", $._expression_not_comma), "}",
            optional(seq("->", optional("mut"), choice(
              field("result_type", $.type),
              // `auto<r>`: an inferred carrier result with a named region.
              seq(field("result_type", alias("auto", $.primitive_type)),
                "<", field("result_region", $.lifetime_argument), ">"),
            ))), ";",
          ), $.iteration_requirement),
        )), "}",
      ),

    iteration_requirement: ($) => seq(
      "for", "(", field("binding", $.range_for_declaration), ":",
      field("range", $.expression), ")", "{", repeat($.static_assert_declaration), "}",
    ),

    layout_query_expression: ($) =>
      seq(
        field("operator", choice("sizeof", "alignof")),
        "(",
        field("type", $.type),
        ")",
      ),

    this_expression: () => "this",
    nullptr_literal: () => "nullptr",

    literal: ($) =>
      choice(
        $.integer_literal,
        $.float_literal,
        $.string_literal,
        $.character_literal,
        $.boolean_literal,
      ),

    boolean_literal: () => choice("true", "false"),
    // `_` digit separators and Rust-style suffixes (`10u8`, `2.5f32`). In a
    // hexadecimal literal `f` is a digit, so `0x1f32` stays an integer.
    integer_literal: () =>
      /(0[xX][0-9a-fA-F_]+|0[bB][01_]+|[0-9][0-9_]*)([iu](8|16|32|64))?/,
    float_literal: () =>
      /[0-9][0-9_]*\.[0-9_]+([dD]|f32|f64)?|[0-9][0-9_]*f(32|64)/,
    string_literal: ($) =>
      choice(
        token(seq('"', repeat(choice(/[^"\\\r\n]/, /\\[^\r\n]/)), '"')),
        $._raw_string_literal,
      ),
    character_literal: () =>
      token(seq("'", choice(/[^'\\\r\n]/, /\\[^\r\n]/), "'")),

    _qualified_identifier: ($) => choice($.identifier, $.scoped_identifier),

    scoped_identifier: ($) =>
      prec.left(
        seq(
          field("scope", choice($.identifier, $.scoped_identifier)),
          "::",
          field("name", $._path_segment),
        ),
      ),

    generic_scoped_identifier: ($) =>
      seq(
        field("scope", choice($.identifier, $.scoped_identifier)),
        field("type_arguments", $.type_argument_clause),
        "::",
        field("name", $.identifier),
      ),

    do_while_statement: ($) =>
      seq(
        "do",
        field("body", $.statement),
        "while",
        "(",
        field("condition", $.expression),
        ")",
        ";",
      ),

    conditional_expression: ($) =>
      prec.right(
        PREC.conditional,
        seq(
          field("condition", nonAssignmentExpression($)),
          "?",
          field("consequence", $.expression),
          ":",
          field(
            "alternative",
            choice(
              $.assignment_expression,
              $.conditional_expression,
              nonAssignmentExpression($),
            ),
          ),
        ),
      ),

    identifier: () => /[A-Za-z_][A-Za-z0-9_]*/,
    comment: () =>
      token(
        choice(
          seq("//", /[^\r\n]*/),
          seq(
            "/*",
            repeat(
              choice(
                /[^*\r]/,
                "\r\n",
                seq(/\*+/, choice(/[^/*\r]/, "\r\n")),
              ),
            ),
            /\*+\//,
          ),
        ),
      ),
  },
});

// Prefer prose over comment extras here, but keep generic recovery tokens
// below ordinary GTI identifiers and punctuation in ambiguous error states.
function markupWord(word) {
  return choice(
    token(prec(1, choice("//", "/*"))),
    token(prec(-3, repeat1(choice(word, /\\[{}"\\]/, /\\/)))),
  );
}

function commaSep1(rule) {
  return seq(rule, repeat(seq(",", rule)));
}

function classDeclaration($, kind) {
  return seq(
    optional(field("compiler_binding", $.compiler_type_binding)),
    optional(field("declared_attributes", $.declared_attribute_list)),
    optional(field("attributes", $.class_attribute_list)),
    field("kind", kind),
    choice(
      seq(
        field("name", $.identifier),
        optional(choice(
          field("type_parameters", $.generic_parameter_clause),
          field("type_patterns", $.generic_signature_pattern_clause),
          field("type_patterns", $.generic_argument_profile_clause),
        )),
      ),
      seq(
        field("name", $.scoped_identifier),
        field("type_arguments", $.type_argument_clause),
      ),
    ),
    optional(field("bases", $.base_clause)),
    choice(
      seq(field("body", $.class_body), ";"),
      field("forward_declaration", ";"),
    ),
  );
}

function nonAssignmentExpression($) {
  return choice(
    $.binary_expression,
    $.unary_expression,
    $.call_expression,
    $.macro_invocation,
    $.member_expression,
    $.index_expression,
    $.update_expression,
    $.concept_application,
    $.primary_expression,
  );
}
