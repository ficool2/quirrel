#include "sqpcheader.h"
#include "opcodes.h"
#include "sqstring.h"
#include "sqfuncproto.h"
#include "parser.h"
#include "compiler.h"
#include "compilationcontext.h"
#include "sqtypeparser.h"
#include <stdarg.h>
#include <sq_char_class.h>

namespace SQCompilation {

static bool isConstructorName(const char *name) {
    return strcmp(name, "constructor") == 0;
}

static bool isMetaMethodName(const char *name) {
    if (!name || name[0] != '_') return false;
#define MM_IMPL(mm, mname) if (strcmp(name, mname) == 0) return true;
    METAMETHODS_LIST
#undef MM_IMPL
    return false;
}

static bool canStartImport(const char *name) {
    return strcmp(name, "import") == 0 || strcmp(name, "from") == 0;
}

struct NestingChecker {
    SQParser *_p;
    const uint32_t _max_depth;
    uint32_t _depth;
    NestingChecker(SQParser *p) : _p(p), _depth(0), _max_depth(500) {
        inc();
    }

    ~NestingChecker() {
        _p->_depth -= _depth;
    }

    void inc() {
        if (_p->_depth > _max_depth) {
            _p->reportError("AST too big. Consider simplifying it");
        }
        _p->_depth += 1;
        _depth += 1;
    }
};

SQParser::SQParser(SQVM *v, const char *sourceText, size_t sourceTextSize, const char* sourcename, Arena *astArena, SQCompilationContext &ctx, Comments *comments)
    : _lex(_ss(v), ctx, comments)
    , _ctx(ctx)
    , _astArena(astArena)
    , _docObjectStack(astArena)
{
    _vm=v;
    _lex.Init(sourceText, sourceTextSize);
    _sourcename = sourcename;
    _expression_context = SQE_REGULAR;
    _lang_features = _ss(v)->defaultLangFeatures;
    _depth = 0;
    _token = 0;
    _docObjectStack.push_back(&_moduleDocObject);
}


void SQParser::reportDiagnostic(int32_t id, ...) {
    va_list vargs;
    va_start(vargs, id);

    SourceSpan span = _lex.tokenSpan();
    _ctx.vreportDiagnostic((enum DiagnosticsId)id, span.start.line, span.start.column, span.textWidth(), vargs);

    va_end(vargs);
}


void SQParser::reportError(const char *fmt, ...) {
    va_list vargs;
    va_start(vargs, fmt);

    SourceSpan span = _lex.tokenSpan();
    _ctx.vreportError(span.start.line, span.start.column, span.textWidth(), fmt, vargs);

    va_end(vargs);
}


bool SQParser::ProcessPosDirective()
{
    const char *sval = _lex._svalue;
    if (strncmp(sval, "pos:", 4) != 0)
        return false;

    sval += 4;
    if (!sq_isdigit(*sval)) {
        reportError("expected line number after #pos:");
        return false;
    }
    char * next = NULL;
    _lex._currentline = scstrtol(sval, &next, 10);
    if (!next || *next != ':') {
        reportError("expected ':'");
        return false;
    }
    next++;
    if (!sq_isdigit(*next)) {
        reportError("expected column number after #pos:<line>:");
        return false;
    }
    _lex._currentcolumn = scstrtol(next, NULL, 10);
    return true;
}

struct SQPragmaDescriptor {
  const char *id;
  SQInteger setFlags, clearFlags;
};

static const SQPragmaDescriptor pragmaDescriptors[] = {
  { "strict", LF_STRICT, 0 },
  { "relaxed", 0, LF_STRICT },
  { "forbid-root-table", LF_FORBID_ROOT_TABLE, 0 },
  { "allow-root-table", 0, LF_FORBID_ROOT_TABLE },
  { "disable-optimizer", LF_DISABLE_OPTIMIZER, 0 },
  { "enable-optimizer", 0, LF_DISABLE_OPTIMIZER },
  { "forbid-delete-operator", LF_FORBID_DELETE_OP, 0 },
  { "allow-delete-operator", 0, LF_FORBID_DELETE_OP },
  { "forbid-clone-operator", LF_FORBID_CLONE_OP, 0 },
  { "allow-clone-operator", 0, LF_FORBID_CLONE_OP },
  { "forbid-switch-statement", LF_FORBID_SWITCH_STMT, 0 },
  { "allow-switch-statement", 0, LF_FORBID_SWITCH_STMT },
  { "forbid-implicit-type-methods", LF_FORBID_IMPLICIT_TYPE_METHODS, 0 },
  { "allow-implicit-type-methods", 0, LF_FORBID_IMPLICIT_TYPE_METHODS },
  { "forbid-compiler-internals", 0, LF_ALLOW_COMPILER_INTERNALS },
  { "allow-compiler-internals", LF_ALLOW_COMPILER_INTERNALS, 0 },
};

Statement* SQParser::parseDirectiveStatement()
{
    const char *sval = _lex._svalue;

    bool applyToDefault = false;
    if (strncmp(sval, "default:", 8) == 0) {
        applyToDefault = true;
        sval += 8;
    }

    const SQPragmaDescriptor *pragmaDesc = nullptr;

    for (const auto &desc : pragmaDescriptors) {
      if (strcmp(sval, desc.id) == 0) {
        pragmaDesc = &desc;
        break;
      }
    }

    if (pragmaDesc == nullptr) {
      reportError("unsupported directive '%s'", sval);
      return nullptr;
    }

    SQInteger setFlags = pragmaDesc->setFlags, clearFlags = pragmaDesc->clearFlags;

    DirectiveStmt *d = newNode<DirectiveStmt>(_lex.tokenSpan());
    d->name = pragmaDesc->id;
    d->applyToDefault = applyToDefault;
    d->setFlags = setFlags;
    d->clearFlags = clearFlags;

    _lang_features = (_lang_features | setFlags) & ~clearFlags;
    if (applyToDefault)
        _ss(_vm)->defaultLangFeatures = (_ss(_vm)->defaultLangFeatures | setFlags) & ~clearFlags;

    if (!Lex()) return nullptr;
    return d;
}

void SQParser::checkBraceIndentationStyle()
{
  if (_token == '{' && (_lex._prevflags & TF_PREP_EOL))
    reportDiagnostic(DiagnosticsId::DI_EGYPT_BRACES);
}

bool SQParser::Lex()
{
    _prevTokEnd = _lex.currentPos();
    _token = _lex.Lex();
    if (_ctx.hasError()) return false;

    while (_token == TK_DIRECTIVE)
    {
        bool endOfLine = (_lex._prevtoken == '\n');
        bool handled = ProcessPosDirective();
        if (_ctx.hasError()) return false;
        if (handled) {
            _token = _lex.Lex();
            if (_ctx.hasError()) return false;
            if (endOfLine)
                _lex._prevtoken = '\n';
        } else
            break;
    }

    const bool forceIdentifier =
           (_token == TK_CLONE && (_lang_features & LF_FORBID_CLONE_OP))
        || ((_token == TK_SWITCH || _token == TK_CASE || _token == TK_DEFAULT) && (_lang_features & LF_FORBID_SWITCH_STMT));

    if (forceIdentifier) {
      _token = TK_IDENTIFIER;
      _lex.SetStringValue();
    }
    return true;
}


Expr* SQParser::Expect(SQInteger tok)
{
    if(_token != tok) {
        if(tok > 255) {
            const char *etypename;
            switch(tok)
            {
            case TK_IDENTIFIER:
                etypename = "IDENTIFIER";
                break;
            case TK_STRING_LITERAL:
                etypename = "STRING_LITERAL";
                break;
            case TK_INTEGER:
                etypename = "INTEGER";
                break;
            case TK_FLOAT:
                etypename = "FLOAT";
                break;
            default:
                etypename = _lex.Tok2Str(tok);
            }
            reportError("expected '%s'", etypename);
            return nullptr;
        }
        else {
            char s[2] = {(char)tok, 0};
            reportError("expected '%s'", s);
            return nullptr;
        }
    }
    Expr *ret = NULL;
    switch(tok)
    {
    case TK_IDENTIFIER:
        ret = newId(_lex._svalue);
        break;
    case TK_STRING_LITERAL:
        ret = newStringLiteral(_lex._svalue);
        break;
    case TK_INTEGER:
        ret = newNode<LiteralExpr>(_lex.tokenSpan(), _lex._nvalue);
        break;
    case TK_FLOAT:
        ret = newNode<LiteralExpr>(_lex.tokenSpan(), _lex._fvalue);
        break;
    }
    if (!Lex()) return nullptr;
    return ret;
}


bool SQParser::OptionalSemicolon()
{
    if (_token == ';') return Lex();
    if (IsEndOfStatement()) return true;
    reportError("end of statement expected (; or lf)");
    return false;
}


RootBlock* SQParser::parse()
{
    if (!Lex()) return nullptr;
    SourceLoc start = _lex.tokenStart();
    RootBlock *rootBlock = newNode<RootBlock>(arena(), start);
    parseModuleHeader(rootBlock);
    if (_ctx.hasError()) return nullptr;
    while(_token > 0){
        auto *statement = parseStatement();
        if (_ctx.hasError()) return nullptr;
        rootBlock->addStatement(statement);
        if(_lex._prevtoken != '}' && _lex._prevtoken != ';') {
            if (!OptionalSemicolon()) return nullptr;
        }
    }
    appendExportReturn(rootBlock);
    if (_ctx.hasError()) return nullptr;
    rootBlock->setSpanEnd(_lex.currentPos());
    return rootBlock;
}


// Header: [docstring] directive* import*. Only here can directives change
// _lang_features, so one feature set covers the whole file.
void SQParser::parseModuleHeader(RootBlock *root)
{
    if (_token == TK_DOCSTRING) {
        onDocString(_lex._svalue);
        if (_ctx.hasError()) return;
        if (!Lex()) return;
        if (!OptionalSemicolon()) return;
    }
    while (_token == TK_DIRECTIVE) {
        auto *statement = parseDirectiveStatement();
        if (_ctx.hasError()) return;
        root->addStatement(statement);
        if (!OptionalSemicolon()) return;
    }
    while (_token == TK_IDENTIFIER && canStartImport(_lex._svalue)) {
        auto *statement = parseImportStatement();
        if (_ctx.hasError()) return;
        root->addStatement(statement);
        if (!OptionalSemicolon()) return;
    }
}


bool SQParser::isImportOutsideHeader(const Expr *e) const
{
    bool moduleNameFollows = _token == TK_STRING_LITERAL;
    return moduleNameFollows && e->op() == TO_ID && canStartImport(e->asId()->name());
}


Block* SQParser::parseStatements(SourceLoc start)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Block *result = newNode<Block>(arena(), start);
    while(_token != '}' && _token != TK_DEFAULT && _token != TK_CASE) {
        Statement *stmt = parseStatement();
        if (_ctx.hasError()) return nullptr;
        result->addStatement(stmt);
        if(_lex._prevtoken != '}' && _lex._prevtoken != ';') {
            if (!OptionalSemicolon()) return nullptr;
        }
    }
    result->setSpanEnd(result->statements().empty() ? start : _prevTokEnd);
    return result;
}


void SQParser::onDocString(const char *doc_string)
{
    if (_docObjectStack.back() == nullptr)
        return reportError("table docstrings are not supported");
    if (_docObjectStack.back()->getDocString() != nullptr)
        reportError("multiple docstrings in a single block");
    else {
        SQString *docStringCopy = SQString::Create(_ss(_vm), doc_string);
        if (docStringCopy)
            _docObjectStack.back()->setDocString(docStringCopy->_val);
    }
}


Statement* SQParser::parseStatement(bool closeframe)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Statement *result = NULL;

    switch(_token) {
    case ';':
        result = newNode<EmptyStatement>(_lex.tokenSpan());
        if (!Lex()) return nullptr;
        break;
    case TK_DOCSTRING: {
        SourceSpan span = _lex.tokenSpan();
        onDocString(_lex._svalue);
        if (_ctx.hasError()) return nullptr;
        result = newNode<EmptyStatement>(span);
        if (!Lex()) return nullptr;
        break;
    }
    case TK_DIRECTIVE:
        reportError("directives must be at the top of the file, before imports");
        return nullptr;
    case TK_IF:     return parseIfStatement();
    case TK_WHILE:  return parseWhileStatement();
    case TK_DO:     return parseDoWhileStatement();
    case TK_FOR:    return parseForStatement();
    case TK_FOREACH:return parseForEachStatement();
    case TK_SWITCH: return parseSwitchStatement();
    case TK_LOCAL:
    case TK_LET:
        result = parseLocalDeclStatement();
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_RETURN:
    case TK_YIELD: {
        bool isReturn = (_token == TK_RETURN);
        SourceSpan keywordSpan = _lex.tokenSpan();
        if (!Lex()) return nullptr;

        Expr *arg = NULL;
        if(!IsEndOfStatement()) {
            arg = Expression(SQE_RVALUE);
            if (_ctx.hasError()) return nullptr;
        }

        if (isReturn) {
            ReturnStatement *ret = newNode<ReturnStatement>(keywordSpan, arg);
            if (_depth == 1 && !_rootReturn)
                _rootReturn = ret;
            return ret;
        } else {
            return newNode<YieldStatement>(keywordSpan, arg);
        }
    }
    case TK_BREAK: {
        SourceSpan span = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        return newNode<BreakStatement>(span, nullptr);
    }
    case TK_CONTINUE: {
        SourceSpan span = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        return newNode<ContinueStatement>(span, nullptr);
    }
    case TK_FUNCTION: {
        SourceLoc funcStart = _lex.tokenStart();
        result = parseLocalFunctionExprStmt(false, funcStart);
        if (_ctx.hasError()) return nullptr;
        break;
    }
    case TK_ASYNC: {
        SourceLoc asyncStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        if (_token != TK_FUNCTION) {
            reportError("expected function");
            return nullptr;
        }
        result = parseLocalFunctionExprStmt(false, asyncStart, /*isAsync=*/true);
        if (_ctx.hasError()) return nullptr;
        break;
    }
    case TK_CLASS: {
        SourceLoc classStart = _lex.tokenStart();
        result = parseLocalClassExprStmt(false, classStart);
        if (_ctx.hasError()) return nullptr;
        break;
    }
    case TK_ENUM:
        result = parseEnumStatement(false);
        if (_ctx.hasError()) return nullptr;
        break;
    case '{':
    {
        SourceLoc blockStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Block *block = parseStatements(blockStart);
        if (_ctx.hasError()) return nullptr;
        block->setSpanEnd(_lex.currentPos());
        Expect('}');
        if (_ctx.hasError()) return nullptr;
        result = block;
        break;
    }
    case TK_TRY:
        result = parseTryCatchStatement();
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_THROW: {
        SourceSpan keywordSpan = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        Expr *e = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;
        return newNode<ThrowStatement>(keywordSpan, e);
    }
    case TK_CONST:
        result = parseConstStatement(false);
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_GLOBAL: {
        SourceLoc globalStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        if (_token == TK_CONST) {
            result = parseConstStatement(true, globalStart);
            if (_ctx.hasError()) return nullptr;
        }
        else if (_token == TK_ENUM)
        {
            result = parseEnumStatement(true, globalStart);
            if (_ctx.hasError()) return nullptr;
        }
        else
        {
            reportError("global can be applied to const and enum only");
            return nullptr;
        }
        break;
    }
    default: {
        // Check for contextual 'export' keyword
        if (_depth == 1 && _token == TK_IDENTIFIER && strcmp(_lex._svalue, "export") == 0) {
            result = parseExportStatement();
            if (_ctx.hasError()) return nullptr;
            break;
        }
        Expr *e = Expression(SQE_REGULAR);
        if (_ctx.hasError()) return nullptr;
        if (isImportOutsideHeader(e)) {
            _ctx.reportError(e, "import statements must be at the top of the file, after directives");
            return nullptr;
        }
        return newNode<ExprStatement>(e);
      }
    }

    assert(result);

    return result;
}


Expr* SQParser::parseCommaExpr(SQExpressionContext expression_context)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *expr = Expression(expression_context);
    if (_ctx.hasError()) return nullptr;

    if (_token == ',') {
        ArenaVector<Expr *> exprs(arena());
        exprs.push_back(expr);
        while (_token == ',') {
            if (!Lex()) return nullptr;
            auto *value = Expression(expression_context);
            if (_ctx.hasError()) return nullptr;
            exprs.push_back(value);
        }
        expr = newNode<CommaExpr>(arena(), std::move(exprs));
    }

    return expr;
}


Expr* SQParser::parseSpreadOrExpression(SQExpressionContext expression_context)
{
    if (_token != TK_VARPARAMS)
        return Expression(expression_context);

    SourceLoc spreadStart = _lex.tokenStart();
    if (!Lex()) return nullptr;
    Expr *source = Expression(expression_context);
    if (_ctx.hasError()) return nullptr;
    return newNode<UnExpr>(TO_SPREAD, spreadStart, source);
}


Expr* SQParser::Expression(SQExpressionContext expression_context)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SQExpressionContext saved_expression_context = _expression_context;
    _expression_context = expression_context;

    Expr *expr = LogicalNullCoalesceExp();
    if (_ctx.hasError()) return nullptr;

    switch(_token)  {
    case '=':
    case TK_NEWSLOT:
    case TK_MINUSEQ:
    case TK_PLUSEQ:
    case TK_MULEQ:
    case TK_DIVEQ:
    case TK_MODEQ:
    case TK_OREQ:
    case TK_ANDEQ:
    case TK_XOREQ:
    case TK_SHIFTLEQ:
    case TK_SHIFTREQ:
    case TK_USHIFTREQ: {
        SQInteger op = _token;
        if (!Lex()) return nullptr;
        Expr *e2 = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;

        switch (op) {
        case TK_NEWSLOT:
            expr = newNode<BinExpr>(TO_NEWSLOT, expr, e2);
            break;
        case '=': //ASSIGN
            switch (expression_context)
            {
            case SQE_IF:
                reportError("'=' inside 'if' is forbidden");
                return nullptr;
            case SQE_LOOP_CONDITION:
                reportError("'=' inside 'loop condition' is forbidden");
                return nullptr;
            case SQE_SWITCH:
                reportError("'=' inside 'switch' is forbidden");
                return nullptr;
            case SQE_FUNCTION_ARG:
                reportError("'=' inside 'function argument' is forbidden");
                return nullptr;
            case SQE_RVALUE:
                reportError("'=' inside 'expression' is forbidden");
                return nullptr;
            case SQE_ARRAY_ELEM:
                reportError("'=' inside 'array element' is forbidden");
                return nullptr;
            case SQE_REGULAR:
                break;
            }
            expr = newNode<BinExpr>(TO_ASSIGN, expr, e2);
            break;
        case TK_MINUSEQ: expr = newNode<BinExpr>(TO_MINUSEQ, expr, e2); break;
        case TK_PLUSEQ: expr = newNode<BinExpr>(TO_PLUSEQ, expr, e2); break;
        case TK_MULEQ: expr = newNode<BinExpr>(TO_MULEQ, expr, e2); break;
        case TK_DIVEQ: expr = newNode<BinExpr>(TO_DIVEQ, expr, e2); break;
        case TK_MODEQ: expr = newNode<BinExpr>(TO_MODEQ, expr, e2); break;
        case TK_OREQ: expr = newNode<BinExpr>(TO_OREQ, expr, e2); break;
        case TK_ANDEQ: expr = newNode<BinExpr>(TO_ANDEQ, expr, e2); break;
        case TK_XOREQ: expr = newNode<BinExpr>(TO_XOREQ, expr, e2); break;
        case TK_SHIFTLEQ: expr = newNode<BinExpr>(TO_SHLEQ, expr, e2); break;
        case TK_SHIFTREQ: expr = newNode<BinExpr>(TO_SHREQ, expr, e2); break;
        case TK_USHIFTREQ: expr = newNode<BinExpr>(TO_USHREQ, expr, e2); break;
        }
    }
    break;
    case '?': {
        if (!Consume('?')) return nullptr;

        Expr *ifTrue = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;

        Expect(':');
        if (_ctx.hasError()) return nullptr;

        Expr *ifFalse = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;

        expr = newNode<TerExpr>(expr, ifTrue, ifFalse);
    }
    break;
    }

    _expression_context = saved_expression_context;
    return expr;
}


template<typename T> Expr* SQParser::BIN_EXP(T f, enum TreeOp top, Expr *lhs)
{

    SQInteger prevTok = _lex._prevtoken, tok = _token;
    unsigned prevFlags = _lex._prevflags;

    if (!Lex()) return nullptr;

    checkSuspiciousUnaryOp(prevTok, tok, prevFlags);

    SQExpressionContext old = _expression_context;
    _expression_context = SQE_RVALUE;

    Expr *rhs = (this->*f)();
    if (_ctx.hasError()) return nullptr;

    _expression_context = old;

    return newNode<BinExpr>(top, lhs, rhs);
}


Expr* SQParser::LogicalNullCoalesceExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = LogicalOrExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        if (_token == TK_NULLCOALESCE) {
            if (!Lex()) return nullptr;

            Expr *rhs = LogicalNullCoalesceExp();
            if (_ctx.hasError()) return nullptr;
            lhs = newNode<BinExpr>(TO_NULLC, lhs, rhs);
        }
        else return lhs;
    }
}


Expr* SQParser::LogicalOrExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = LogicalAndExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        if (_token == TK_OR) {
            if (!Lex()) return nullptr;

            Expr *rhs = LogicalOrExp();
            if (_ctx.hasError()) return nullptr;
            lhs = newNode<BinExpr>(TO_OROR, lhs, rhs);
        }
        else return lhs;
    }
}

Expr* SQParser::LogicalAndExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = BitwiseOrExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case TK_AND: {
            if (!Lex()) return nullptr;

            Expr *rhs = LogicalAndExp();
            if (_ctx.hasError()) return nullptr;
            lhs = newNode<BinExpr>(TO_ANDAND, lhs, rhs);
        }
        default:
            return lhs;
        }
    }
}

Expr* SQParser::BitwiseOrExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = BitwiseXorExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        if (_token == '|') {
            return BIN_EXP(&SQParser::BitwiseOrExp, TO_OR, lhs);
        }
        else return lhs;
    }
}

Expr* SQParser::BitwiseXorExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr * lhs = BitwiseAndExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        if (_token == '^') {
            lhs = BIN_EXP(&SQParser::BitwiseAndExp, TO_XOR, lhs);
            if (_ctx.hasError()) return nullptr;
        }
        else return lhs;
    }
}

Expr* SQParser::BitwiseAndExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = EqExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        if (_token == '&') {
            lhs = BIN_EXP(&SQParser::EqExp, TO_AND, lhs);
            if (_ctx.hasError()) return nullptr;
        }
        else return lhs;
    }
}

Expr* SQParser::EqExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = CompExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case TK_EQ: lhs = BIN_EXP(&SQParser::CompExp, TO_EQ, lhs); break;
        case TK_NE: lhs = BIN_EXP(&SQParser::CompExp, TO_NE, lhs); break;
        case TK_3WAYSCMP: lhs = BIN_EXP(&SQParser::CompExp, TO_3CMP, lhs); break;
        default: return lhs;
        }
        if (_ctx.hasError()) return nullptr;
    }
}

Expr* SQParser::CompExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = ShiftExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case '>': lhs = BIN_EXP(&SQParser::ShiftExp, TO_GT, lhs); break;
        case '<': lhs = BIN_EXP(&SQParser::ShiftExp, TO_LT, lhs); break;
        case TK_GE: lhs = BIN_EXP(&SQParser::ShiftExp, TO_GE, lhs); break;
        case TK_LE: lhs = BIN_EXP(&SQParser::ShiftExp, TO_LE, lhs); break;
        case TK_IN: lhs = BIN_EXP(&SQParser::ShiftExp, TO_IN, lhs); break;
        case TK_INSTANCEOF: lhs = BIN_EXP(&SQParser::ShiftExp, TO_INSTANCEOF, lhs); break;
        case TK_NOT: {
            if (!Lex()) return nullptr;
            if (_token == TK_IN) {
                lhs = BIN_EXP(&SQParser::ShiftExp, TO_IN, lhs);
                if (_ctx.hasError()) return nullptr;
                lhs = newNode<UnExpr>(TO_NOT, lhs->sourceSpan().start, lhs);
            }
            else
            {
                reportError("expected 'in'");
                return nullptr;
            }
        }
        default: return lhs;
        }
        if (_ctx.hasError()) return nullptr;
    }
}

Expr* SQParser::ShiftExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = PlusExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case TK_USHIFTR: lhs = BIN_EXP(&SQParser::PlusExp, TO_USHR, lhs); break;
        case TK_SHIFTL: lhs = BIN_EXP(&SQParser::PlusExp, TO_SHL, lhs); break;
        case TK_SHIFTR: lhs = BIN_EXP(&SQParser::PlusExp, TO_SHR, lhs); break;
        default: return lhs;
        }
        if (_ctx.hasError()) return nullptr;
    }
}

void SQParser::checkSuspiciousUnaryOp(SQInteger pprevTok, SQInteger tok, unsigned pprevFlags) {
  if (tok == '+' || tok == '-') {
    if (_expression_context == SQE_ARRAY_ELEM || _expression_context == SQE_FUNCTION_ARG) {
      if ((pprevFlags & (TF_PREP_EOL | TF_PREP_SPACE)) && (pprevTok != ',') && ((_lex._prevflags & TF_PREP_SPACE) == 0)) {
        reportDiagnostic(DiagnosticsId::DI_NOT_UNARY_OP, tok == '+' ? "+" : "-");
      }
    }
  }
}

Expr* SQParser::PlusExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = MultExp();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case '+': lhs = BIN_EXP(&SQParser::MultExp, TO_ADD, lhs); break;
        case '-': lhs = BIN_EXP(&SQParser::MultExp, TO_SUB, lhs); break;

        default: return lhs;
        }
        if (_ctx.hasError()) return nullptr;
    }
}

Expr* SQParser::MultExp()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *lhs = PrefixedExpr();
    if (_ctx.hasError()) return nullptr;
    for (;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch (_token) {
        case '*': lhs = BIN_EXP(&SQParser::PrefixedExpr, TO_MUL, lhs); break;
        case '/': lhs = BIN_EXP(&SQParser::PrefixedExpr, TO_DIV, lhs); break;
        case '%': lhs = BIN_EXP(&SQParser::PrefixedExpr, TO_MOD, lhs); break;

        default: return lhs;
        }
        if (_ctx.hasError()) return nullptr;
    }
}

void SQParser::checkSuspiciousBracket() {
  assert(_token == '(' || _token == '[');
  if (_expression_context == SQE_ARRAY_ELEM || _expression_context == SQE_FUNCTION_ARG) {
    if (_lex._prevtoken != ',') {
      if (_lex._prevflags & (TF_PREP_EOL | TF_PREP_SPACE)) {
        char op[] = { (char)_token, '\0' };
        reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_BRACKET, op, _token == '(' ? "function call" : "access to member");
      }
    }
  }
}

static const char *opname(SQInteger op) {
  switch (op)
  {
    case '.': return ".";
    case TK_NULLGETSTR: return "?.";
    case TK_TYPE_METHOD_GETSTR: return ".$";
    case TK_NULLABLE_TYPE_METHOD_GETSTR: return "?.$";
    default: return "<unknown>";
  }
}

Expr* SQParser::PrefixedExpr()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    //if 'pos' != -1 the previous variable is a local variable
    SQInteger pos;
    Expr *e = Factor(pos);
    if (_ctx.hasError()) return nullptr;
    bool nextIsNullable = false;
    for(;;) {
        nc.inc();
        if (_ctx.hasError()) return nullptr;
        switch(_token) {
        case '.':
        case TK_NULLGETSTR:
        case TK_TYPE_METHOD_GETSTR:
        case TK_NULLABLE_TYPE_METHOD_GETSTR: {
            if (_token == TK_NULLGETSTR || _token == TK_NULLABLE_TYPE_METHOD_GETSTR || nextIsNullable) {
                nextIsNullable = true;
            }

            bool isTypeMethod = _token == TK_TYPE_METHOD_GETSTR || _token == TK_NULLABLE_TYPE_METHOD_GETSTR;

            SQInteger tok = _token;

            if (!Lex()) return nullptr;

            if ((_lex._prevflags & (TF_PREP_SPACE | TF_PREP_EOL)) != 0) {
              reportError("Separate access operator '%s' with its following name is forbidden", opname(tok));
              return nullptr;
            }

            Expr *receiver = e;
            Id *id = (Id *)Expect(TK_IDENTIFIER);
            if (_ctx.hasError()) return nullptr;
            assert(id);
            // Use end from Id's span (after the identifier)
            e = newNode<GetFieldExpr>(receiver, id->name(), nextIsNullable, isTypeMethod, id->sourceSpan().end); //-V522
            break;
        }
        case '[':
        case TK_NULLGETOBJ: {
            if (_token == TK_NULLGETOBJ || nextIsNullable) {
                nextIsNullable = true;
            }
            if(_lex._prevtoken == '\n')
            {
                reportError("cannot break deref/or comma needed after [exp]=exp slot declaration");
                return nullptr;
            }
            if (_token == '[')
              checkSuspiciousBracket();

            if (!Lex()) return nullptr;
            Expr *receiver = e;
            Expr *key = Expression(SQE_RVALUE);
            if (_ctx.hasError()) return nullptr;
            SourceLoc end = _lex.currentPos();
            Expect(']');
            if (_ctx.hasError()) return nullptr;
            e = newNode<GetSlotExpr>(receiver, key, nextIsNullable, end);
            break;
        }
        case TK_MINUSMINUS:
        case TK_PLUSPLUS:
            {
                nextIsNullable = false;
                if(IsEndOfStatement()) return e;
                SQInteger diff = (_token==TK_MINUSMINUS) ? -1 : 1;
                SourceLoc opEnd = _lex.currentPos();
                if (!Lex()) return nullptr;
                e = newNode<IncExpr>(e, diff, IF_POSTFIX, opEnd);
            }
            return e;
        case '(':
        case TK_NULLCALL: {
            if (_lex._prevflags & TF_PREP_EOL && _token == '(') {
                reportDiagnostic(DiagnosticsId::DI_PAREN_IS_FUNC_CALL);
            }
            SQInteger nullcall = (_token==TK_NULLCALL || nextIsNullable);
            nextIsNullable = !!nullcall;
            CallExpr *call = newNode<CallExpr>(arena(), e, nullcall);

            if (_token == '(')
              checkSuspiciousBracket();

            if (!Lex()) return nullptr;
            while (_token != ')') {
                auto *value = Expression(SQE_FUNCTION_ARG);
                if (_ctx.hasError()) return nullptr;
                call->addArgument(value);
                if (_token == ',') {
                    if (!Lex()) return nullptr;
                }
            }

            call->setSpanEnd(_lex.currentPos());
            if (!Lex()) return nullptr;
            e = call;
            break;
        }
        default: return e;
        }
    }
}

static void appendStringData(sqvector<char> &dst, const char *b) {
  while (*b) {
    dst.push_back(*b++);
  }
}

Expr *SQParser::parseStringTemplate() {

    // '$' TK_TEMPLATE_PREFIX? (arg TK_TEMPLATE_INFIX)* arg? TK_TEMPLATE_SUFFX

    SourceLoc dollarStart = _lex.tokenStart();

    _lex._state = LS_TEMPLATE;
    _lex._expectedToken = TK_TEMPLATE_PREFIX;

    if (!Lex()) return nullptr;
    int idx = 0;

    sqvector<char> formatString(_ctx.allocContext());
    sqvector<Expr *> args(_ctx.allocContext());
    char buffer[64] = {0};

    SourceLoc fmtStart = _lex.tokenStart();
    SQInteger tok = -1;

    while ((tok = _token) != SQUIRREL_EOB) {

      if (tok != TK_TEMPLATE_PREFIX && tok != TK_TEMPLATE_INFIX && tok != TK_TEMPLATE_SUFFIX) {
          reportError("expected 'STRING_LITERAL'");
          return nullptr;
      }

      appendStringData(formatString, _lex._svalue);
      if (tok != TK_TEMPLATE_SUFFIX) {
        snprintf(buffer, sizeof buffer, "%d", idx++);
        appendStringData(formatString, buffer);
        _lex._expectedToken = -1;
        _lex._state = LS_REGULAR;
        if (!Lex()) return nullptr;
        Expr *arg = Expression(SQE_FUNCTION_ARG);
        if (_ctx.hasError()) return nullptr;
        args.push_back(arg);

        if (_token != '}') {
            reportError("expected '}'");
            return nullptr;
        }

        formatString.push_back('}');

        _lex._state = LS_TEMPLATE;
        _lex._expectedToken = TK_TEMPLATE_INFIX;
      }
      else {
        break;
      }
      if (!Lex()) return nullptr;
    }

    formatString.push_back('\0');

    SourceLoc templateEnd = _lex.currentPos();

    Expr *result = nullptr;
    SourceSpan fmtSpan = {fmtStart, templateEnd};
    LiteralExpr *fmt = newNode<LiteralExpr>(fmtSpan, copyString(&formatString[0]));

    if (args.empty()) {
      result = fmt;
    }
    else {
      // GetFieldExpr: from fmt start to current position (synthetic .subst access)
      Expr *callee = newNode<GetFieldExpr>(fmt, "subst", false, /* force type method */ true, templateEnd);
      // CallExpr: from callee start to end of arguments (which is templateEnd for string templates)
      CallExpr *call = newNode<CallExpr>(arena(), callee, false, templateEnd);

      for (Expr *arg : args)
        call->addArgument(arg);

      result = call;
    }

    result->setSpanStart(dollarStart);

    _lex._expectedToken = -1;
    _lex._state = LS_REGULAR;
    if (!Lex()) return nullptr;

    return result;
}

Expr* SQParser::Factor(SQInteger &pos)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *r = NULL;

    switch(_token)
    {
    case TK_STRING_LITERAL:
        r = newStringLiteral(_lex._svalue);
        if (!Lex()) return nullptr;
        break;
    case TK_TEMPLATE_OP:
        r = parseStringTemplate();
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_IDENTIFIER:
        r = newId(_lex._svalue);
        if (!Lex()) return nullptr;
        break;
    case TK_THIS: {
        SourceSpan span = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        r = newNode<Id>(span, "this");
        break;
    }
    case TK_DOUBLE_COLON: { // "::"
        if (_lang_features & LF_FORBID_ROOT_TABLE) {
            reportError("Access to root table is forbidden");
            return nullptr;
        }
        SourceSpan span = _lex.tokenSpan();
        _token = '.'; /* hack: drop into PrefixExpr, case '.'*/
        r = newNode<RootTableAccessExpr>(span);
        break;
    }
    case TK_NULL: {
        SourceSpan span = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span);
        break;
    }
    case TK_INTEGER: {
        SourceSpan span = _lex.tokenSpan();
        SQInteger val = _lex._nvalue;
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span, val);
        break;
    }
    case TK_FLOAT: {
        SourceSpan span = _lex.tokenSpan();
        SQFloat val = _lex._fvalue;
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span, val);
        break;
    }
    case TK_TRUE: case TK_FALSE: {
        SourceSpan span = _lex.tokenSpan();
        bool val = (_token == TK_TRUE);
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span, val);
        break;
    }
    case '[': {
            SourceLoc start = _lex.tokenStart();
            if (!Lex()) return nullptr;
            ArrayExpr *arr = newNode<ArrayExpr>(arena(), start);
            bool commaSeparated = false;
            bool spaceSeparated = false;
            bool reported = false;
            while(_token != ']') {
                Expr *v = parseSpreadOrExpression(SQE_ARRAY_ELEM);
                if (_ctx.hasError()) return nullptr;
                arr->addValue(v);
                if (_token == ',') {
                    commaSeparated = true;
                }
                else if (_token != ']') {
                    spaceSeparated = true;
                }

                if (commaSeparated && spaceSeparated && !reported) {
                    reported = true; // do not spam in output, a single diag seems to be enough
                    reportDiagnostic(DiagnosticsId::DI_MIXED_SEPARATORS, "elements of array");
                }

                if (_token == ',') {
                    if (!Lex()) return nullptr;
                }
            }
            arr->setSpanEnd(_lex.currentPos());
            if (!Lex()) return nullptr;
            r = arr;
        }
        break;
    case '{': {
        SourceLoc start = _lex.tokenStart();
        if (!Lex()) return nullptr;
        TableExpr *t = newNode<TableExpr>(arena(), start);
        _docObjectStack.push_back(nullptr);
        ParseTableOrClass(t, ',', '}');
        if (_ctx.hasError()) return nullptr;
        _docObjectStack.pop_back();
        // TableExpr end is set by ParseTableOrClass via Lex() after '}'
        r = t;
        break;
    }
    case TK_FUNCTION:
        r = FunctionExp(false);
        if (_ctx.hasError()) return nullptr;
        break;
    case '@':
        r = FunctionExp(true);
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_CLASS: {
        SourceLoc classStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        r = ClassExp(classStart, NULL);
        if (_ctx.hasError()) return nullptr;
        break;
    }
    case '-': {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        switch(_token) {
        case TK_INTEGER: {
            SourceSpan span = {opStart, _lex.currentPos()};
            SQInteger val = -_lex._nvalue;
            if (!Lex()) return nullptr;
            r = newNode<LiteralExpr>(span, val);
            break;
        }
        case TK_FLOAT: {
            SourceSpan span = {opStart, _lex.currentPos()};
            SQFloat val = -_lex._fvalue;
            if (!Lex()) return nullptr;
            r = newNode<LiteralExpr>(span, val);
            break;
        }
        default:
            Expr *argument = PrefixedExpr();
            if (_ctx.hasError()) return nullptr;
            r = newNode<UnExpr>(TO_NEG, opStart, argument);
            break;
        }
        break;
    }
    case '!': {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_NOT, opStart, argument);
        break;
    }
    case '~': {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        if(_token == TK_INTEGER)  {
            SourceSpan span = {opStart, _lex.currentPos()};
            SQInteger val = ~_lex._nvalue;
            if (!Lex()) return nullptr;
            r = newNode<LiteralExpr>(span, val);
        }
        else {
            Expr *argument = PrefixedExpr();
            if (_ctx.hasError()) return nullptr;
            r = newNode<UnExpr>(TO_BNOT, opStart, argument);
        }
        break;
    }
    case TK_TYPEOF: {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_TYPEOF, opStart, argument);
        break;
    }
    case TK_RESUME: {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_RESUME, opStart, argument);
        break;
    }
    case TK_AWAIT: {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_AWAIT, opStart, argument);
        break;
    }
    case TK_ASYNC: {
        SourceLoc asyncStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        if (_token != TK_FUNCTION && _token != '@') {
            reportError("expected function or @");
            return nullptr;
        }
        bool isLambda = (_token == '@');
        FunctionExpr *f = FunctionExp(isLambda);
        if (_ctx.hasError()) return nullptr;
        f->setAsync(true);
        f->setSpanStart(asyncStart);
        r = f;
        break;
    }
    case TK_CLONE: {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_CLONE, opStart, argument);
        break;
    }
    case TK_CONST: {
        SourceLoc opStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *argument = PrefixedExpr();
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_INLINE_CONST, opStart, argument);
        break;
    }
    case TK_MINUSMINUS :
    case TK_PLUSPLUS :
        r = PrefixIncDec(_token);
        if (_ctx.hasError()) return nullptr;
        break;
    case TK_DELETE :
        if (_lang_features & LF_FORBID_DELETE_OP) {
            reportError("Usage of 'delete' operator is forbidden. Use 'o.$rawdelete(\"key\")' instead");
            return nullptr;
        }
        r = DeleteExpr();
        if (_ctx.hasError()) return nullptr;
        break;
    case '(': {
        SourceLoc start = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Expr *inner = Expression(_expression_context);
        if (_ctx.hasError()) return nullptr;
        SourceLoc closeParenEnd = _lex.currentPos();
        Expect(')');
        if (_ctx.hasError()) return nullptr;
        r = newNode<UnExpr>(TO_PAREN, start, inner);
        r->setSpanEnd(closeParenEnd);
        break;
    }
    case TK_CODE_BLOCK_EXPR: {
        if ((_lang_features & LF_ALLOW_COMPILER_INTERNALS) == 0) {
            reportError("Access to compiler internals is forbidden");
            return nullptr;
        }
        SQExpressionContext saved_expression_context = _expression_context;
        _expression_context = SQE_REGULAR;
        SourceLoc start = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Block *blk = parseStatements(start);
        if (_ctx.hasError()) return nullptr;
        blk->setIsExprBlock();
        blk->setSpanEnd(_lex.currentPos());
        r = newNode<CodeBlockExpr>(blk);
        Expect('}');
        if (_ctx.hasError()) return nullptr;
        _expression_context = saved_expression_context;
        break;
    }
    case TK___LINE__: {
        SourceSpan span = _lex.tokenSpan();
        SQInteger val = _lex._currentline;
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span, val);
        break;
    }
    case TK___FILE__: {
        SourceSpan span = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        r = newNode<LiteralExpr>(span, _sourcename);
        break;
    }
    default:
        reportError("expected 'expression'");
        return nullptr;
    }
    return r;
}

void SQParser::ParseTableOrClass(TableExpr *decl, SQInteger separator, SQInteger terminator)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return;
    NewObjectType otype = separator==',' ? NEWOBJ_TABLE : NEWOBJ_CLASS;

    while(_token != terminator) {
        SourceSpan keySpan = _lex.tokenSpan();
        unsigned flags = 0;
        bool isAsync = false;
        SourceLoc asyncKeywordStart;
        //check if is an static
        if(otype == NEWOBJ_CLASS) {
            if(_token == TK_STATIC) {
                flags |= TMF_STATIC;
                if (!Lex()) return;
                keySpan = _lex.tokenSpan();
            }
        }
        if (_token == TK_ASYNC) {
            asyncKeywordStart = _lex.tokenStart();
            if (!Lex()) return;
            if (_token == TK_IDENTIFIER && isConstructorName(_lex._svalue)) {
                return reportError("'async constructor' is not allowed: a constructor must return the new instance, not a Future");
            }
            else if (_token != TK_FUNCTION) {
                return reportError("expected function");
            }
            isAsync = true;
        }

        switch (_token) {
        case TK_DOCSTRING: {
            onDocString(_lex._svalue);
            if (_ctx.hasError()) return;
            if (!Lex()) return;
            break;
        }
        case TK_VARPARAMS: {
            if (otype == NEWOBJ_CLASS)
                return reportError("spread is not allowed in a class");
            SourceLoc spreadStart = _lex.tokenStart();
            if (!Lex()) return;
            Expr *source = Expression(SQE_RVALUE);
            if (_ctx.hasError()) return;
            decl->addMember(nullptr, newNode<UnExpr>(TO_SPREAD, spreadStart, source), flags);
            break;
        }
        case TK_FUNCTION: {
            SourceLoc funcStart = isAsync ? asyncKeywordStart : _lex.tokenStart();
            if (!Lex()) return;
            FuncAttrFlagsType attr = ParseFunctionAttributes();
            if (_ctx.hasError()) return;
            if (isAsync && _token == TK_IDENTIFIER && isMetaMethodName(_lex._svalue)) {
                return reportError("'async' is not allowed on metamethod");
            }
            Id *funcName = (Id *)Expect(TK_IDENTIFIER);
            if (_ctx.hasError()) return;
            assert(funcName);
            LiteralExpr *key = newNode<LiteralExpr>(funcName->sourceSpan(), funcName->name()); //-V522
            Expect('(');
            if (_ctx.hasError()) return;
            FunctionExpr *f = CreateFunction(funcStart, funcName);
            if (_ctx.hasError()) return;
            f->setPure(attr & FATTR_PURE);
            f->setNodiscard(attr & FATTR_NODISCARD);
            if (isAsync)
                f->setAsync(true);
            decl->addMember(key, f, flags);
        }
        break;
        case '[': {
            if (!Lex()) return;

            Expr *key = Expression(SQE_RVALUE); //-V522
            if (_ctx.hasError()) return;
            assert(key);
            Expect(']');
            if (_ctx.hasError()) return;
            Expect('=');
            if (_ctx.hasError()) return;
            Expr *value = Expression(SQE_RVALUE);
            if (_ctx.hasError()) return;
            decl->addMember(key, value, flags | TMF_DYNAMIC_KEY);
            break;
        }
        case TK_STRING_LITERAL: //JSON
            if (otype == NEWOBJ_TABLE) { //only works for tables
                LiteralExpr *key = (LiteralExpr *)Expect(TK_STRING_LITERAL);  //-V522
                if (_ctx.hasError()) return;
                assert(key);
                Expect(':');
                if (_ctx.hasError()) return;
                Expr *expr = Expression(SQE_RVALUE);
                if (_ctx.hasError()) return;
                decl->addMember(key, expr, flags | TMF_JSON);
                break;
            }  //-V796
        default: {
            Id *id = (Id *)Expect(TK_IDENTIFIER);
            if (_ctx.hasError()) return;
            assert(id);
            LiteralExpr *key = newNode<LiteralExpr>(keySpan, id->name()); //-V522

            if (_token == '(' && isConstructorName(id->name())) {
                if (!Lex()) return;
                FunctionExpr *ctor = CreateFunction(keySpan.start, id, false, true);
                if (_ctx.hasError()) return;
                decl->addMember(key, ctor, flags);
            }
            else if ((otype == NEWOBJ_TABLE) &&
                (_token == TK_IDENTIFIER || _token == separator || _token == terminator || _token == '['
                    || _token == TK_FUNCTION || _token == TK_VARPARAMS)) {
                decl->addMember(key, id, flags);
            }
            else {
                Expect('=');
                if (_ctx.hasError()) return;
                Expr *expr = Expression(SQE_RVALUE);
                if (_ctx.hasError()) return;
                decl->addMember(key, expr, flags);
            }
        }
        }
        if (_token == separator) {
            if (!Lex()) return;
        } //optional comma/semicolon
    }

    decl->setSpanEnd(_lex.currentPos());
    if (!Lex()) return;
}

Decl *SQParser::parseLocalFunctionExprStmt(bool assignable, SourceLoc keywordStart, bool isAsync)
{
    SourceLoc funcStart = _lex.tokenStart();

    assert(_token == TK_FUNCTION);
    if (!Lex()) return nullptr;

    FuncAttrFlagsType attr = ParseFunctionAttributes();
    if (_ctx.hasError()) return nullptr;
    Id *varname = (Id *)Expect(TK_IDENTIFIER);
    if (_ctx.hasError()) return nullptr;
    Expect('(');
    if (_ctx.hasError()) return nullptr;
    FunctionExpr *f = CreateFunction(funcStart, varname, false);
    if (_ctx.hasError()) return nullptr;
    f->setPure(attr & FATTR_PURE);
    f->setNodiscard(attr & FATTR_NODISCARD);
    f->setAsync(isAsync);
    VarDecl *d = newNode<VarDecl>(keywordStart, varname, f, assignable); //-V522
    return d;
}

Decl *SQParser::parseLocalClassExprStmt(bool assignable, SourceLoc keywordStart)
{
    SourceLoc classStart = _lex.tokenStart();

    assert(_token == TK_CLASS);
    if (!Lex()) return nullptr;

    Id *varname = (Id *)Expect(TK_IDENTIFIER);
    if (_ctx.hasError()) return nullptr;
    ClassExpr *cls = ClassExp(classStart, NULL);
    if (_ctx.hasError()) return nullptr;
    VarDecl *d = newNode<VarDecl>(keywordStart, varname, cls, assignable); //-V522
    return d;
}

Decl* SQParser::parseLocalDeclStatement(bool onlySingleVariable)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    assert(_token == TK_LET || _token == TK_LOCAL);
    SourceLoc keywordStart = _lex.tokenStart();
    bool assignable = _token == TK_LOCAL;
    if (!Lex()) return nullptr;

    if (_token == TK_FUNCTION) {
        return parseLocalFunctionExprStmt(assignable, keywordStart);
    } else if (_token == TK_CLASS) {
        return parseLocalClassExprStmt(assignable, keywordStart);
    }


    DeclGroup *decls = NULL;
    DestructuringDecl  *dd = NULL;
    Decl *decl = NULL;
    SQInteger destructurer = 0;

    if (_token == '{' || _token == '[') {
        if (onlySingleVariable) {
            reportError("Only single variable declaration is allowed here");
            return nullptr;
        }

        destructurer = _token;
        if (!Lex()) return nullptr;
        // Use keywordStart (position of 'local'/'let') so span includes the keyword
        decls = dd = newNode<DestructuringDecl>(arena(), keywordStart, destructurer == '{' ? DT_TABLE : DT_ARRAY);
    }

    do {
        Id *varname = (Id *)Expect(TK_IDENTIFIER);
        if (_ctx.hasError()) return nullptr;
        assert(varname);
        VarDecl *cur = NULL;
        unsigned typeMask = _token == ':' ? parseTypeMask(destructurer == 0) : ~0u;
        if (_ctx.hasError()) return nullptr;

        // Determine start position:
        // - For destructured vars, use varname's span start (keyword covered by DestructuringDecl)
        // - For first non-destructured var, use keywordStart (to include 'local'/'let')
        // - For subsequent vars in a group, use varname's span start (group covers keyword)
        bool isFirstNonDestructured = (!destructurer && decl == NULL && decls == NULL);
        SourceLoc varStart = isFirstNonDestructured ? keywordStart : varname->sourceSpan().start; //-V522

        if(_token == '=') {
            if (!Lex()) return nullptr;
            Expr *expr = Expression(SQE_REGULAR);
            if (_ctx.hasError()) return nullptr;
            if (!assignable && expr->op() == TO_FUNCTION) {
              FunctionExpr *f = expr->asFunctionExpr();
              if (!f->name() || f->name()[0] == '(') {
                f->setName(varname->name());
              }
            }
            cur = newNode<VarDecl>(varStart, varname, expr, assignable, destructurer != 0); //-V522
        }
        else {
            cur = newNode<VarDecl>(varStart, varname, nullptr, assignable, destructurer != 0);
        }

        cur->setTypeMask(typeMask);

        if (decls) {
            decls->addDeclaration(cur);
        } else if (decl) {
            decls = newNode<DeclGroup>(arena(), keywordStart);
            decls->addDeclaration(static_cast<VarDecl *>(decl));
            decls->addDeclaration(cur);
            decl = decls;
        } else {
            decl = cur;
        }

        if (destructurer) {
            if (_token == ',') {
                if (!Lex()) return nullptr;
                if (_token == ']' || _token == '}')
                    break;
            }
            else if (_token == TK_IDENTIFIER)
                continue;
            else
                break;
        }
        else {
            if (_token == ',') {
                if (onlySingleVariable) {
                    reportError("Only single variable declaration is allowed here");
                    return nullptr;
                }
                if (!Lex()) return nullptr;
            }
            else
                break;
        }
    } while(1);

    if (destructurer) {
        Expect(destructurer=='[' ? ']' : '}');
        if (_ctx.hasError()) return nullptr;
        Expect('=');
        if (_ctx.hasError()) return nullptr;
        assert(dd);
        Expr *value = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;
        dd->setExpression(value);
        return dd;
    } else {
        return decls ? static_cast<Decl*>(decls) : decl;
    }
}

Statement* SQParser::IfLikeBlock(bool &wrapped)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Statement *stmt = NULL;
    if (_token == '{') {
        wrapped = false;
        SourceLoc blockStart = _lex.tokenStart();
        if (!Lex()) return nullptr;
        Block *block = parseStatements(blockStart);
        if (_ctx.hasError()) return nullptr;
        block->setSpanEnd(_lex.currentPos());
        Expect('}');
        if (_ctx.hasError()) return nullptr;
        stmt = block;
    }
    else {
        wrapped = true;
        stmt = parseStatement();
        if (_ctx.hasError()) return nullptr;
        SourceSpan stmtSpan = stmt->sourceSpan(); //-V522
        Block *block = newNode<Block>(arena(), stmtSpan.start);
        block->addStatement(stmt);
        block->setSpanEnd(stmtSpan.end);
        stmt = block;
        if (_lex._prevtoken != '}' && _lex._prevtoken != ';') {
            if (!OptionalSemicolon()) return nullptr;
        }
    }

    return stmt;
}

Statement * SQParser::parseIfStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    SQInteger prevTok = _lex._prevtoken;

    if (!Consume(TK_IF)) return nullptr;

    Statement *initializer = NULL;
    Expr *cond = NULL;

    Expect('(');
    if (_ctx.hasError()) return nullptr;
    if (_token == TK_LOCAL || _token == TK_LET) {
        initializer = parseLocalDeclStatement(true);
        if (_ctx.hasError()) return nullptr;
        assert(initializer);
        if (initializer->asDeclaration()->asVarDecl()->initializer() == NULL) //-V522
        {
            reportError("Initialization required");
            return nullptr;
        }

        if (_token == ';') {
            if (!Lex()) return nullptr;
            cond = Expression(SQE_IF);
            if (_ctx.hasError()) return nullptr;
        }
        else {
            Id* nameId = initializer->asDeclaration()->asVarDecl()->nameId(); //-V522
            cond = newNode<Id>(nameId->sourceSpan(), nameId->name());
        }
    }
    else {
        cond = Expression(SQE_IF);
        if (_ctx.hasError()) return nullptr;
    }
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    checkBraceIndentationStyle();

    bool wrapped = false;

    Statement *thenB = IfLikeBlock(wrapped);
    if (_ctx.hasError()) return nullptr;
    Statement *elseB = NULL;
    if (_token == TK_ELSE) {
        SourceSpan elseSpan = _lex.tokenSpan();
        if (!Lex()) return nullptr;
        if (_token != '{' && prevTok != TK_ELSE && wrapped && start.line != elseSpan.start.line && start.column != elseSpan.start.column) {
          _ctx.reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_FMT, elseSpan.start.line, elseSpan.start.column, elseSpan.textWidth());
        }
        checkBraceIndentationStyle();
        elseB = IfLikeBlock(wrapped);
        if (_ctx.hasError()) return nullptr;
        if (!IsEndOfStatement()) {
          reportDiagnostic(DiagnosticsId::DI_STMT_SAME_LINE, "else");
        }
    }
    else if (!IsEndOfStatement()) {
      reportDiagnostic(DiagnosticsId::DI_STMT_SAME_LINE, "then");
    }


    if (_token != SQUIRREL_EOB && _token != '}' && _token != ']' && _token != ')' && _token != ',') {
      int32_t lastLine = elseB ? elseB->lineEnd() : thenB->lineEnd();
      SourceLoc curTok = _lex.tokenStart();
      if (curTok.line != lastLine && curTok.column > start.column) {
        reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_FMT);
      }
    }

    if (initializer) {
        // wrap initializer and condition in a {} block so they are properly scoped
        Block *block = newNode<Block>(arena(), start);
        block->addStatement(initializer);
        block->addStatement(newNode<IfStatement>(start, cond, thenB, elseB));
        block->setSpanEnd((elseB ? elseB : thenB)->sourceSpan().end);
        return block;
    }
    else {
        return newNode<IfStatement>(start, cond, thenB, elseB);
    }
}

WhileStatement* SQParser::parseWhileStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_WHILE)) return nullptr;

    Expect('(');
    if (_ctx.hasError()) return nullptr;
    Expr *cond = Expression(SQE_LOOP_CONDITION);
    if (_ctx.hasError()) return nullptr;
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    bool wrapped = false;
    checkBraceIndentationStyle();
    Statement *body = IfLikeBlock(wrapped);
    if (_ctx.hasError()) return nullptr;

    if (!IsEndOfStatement()) {
      reportDiagnostic(DiagnosticsId::DI_STMT_SAME_LINE, "while loop body");
    }

    if (_token != SQUIRREL_EOB && _token != '}') {
      SourceLoc curTok = _lex.tokenStart();
      if (curTok.line != body->lineEnd() && curTok.column > start.column) {
        reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_FMT);
      }
    }

    return newNode<WhileStatement>(start, cond, body);
}

DoWhileStatement* SQParser::parseDoWhileStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_DO)) return nullptr; // DO

    bool wrapped = false;
    checkBraceIndentationStyle();
    Statement *body = IfLikeBlock(wrapped);
    if (_ctx.hasError()) return nullptr;

    Expect(TK_WHILE);
    if (_ctx.hasError()) return nullptr;

    Expect('(');
    if (_ctx.hasError()) return nullptr;
    Expr *cond = Expression(SQE_LOOP_CONDITION);
    if (_ctx.hasError()) return nullptr;
    SourceLoc end = _lex.currentPos();
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    return newNode<DoWhileStatement>(start, body, cond, end);
}

ForStatement* SQParser::parseForStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_FOR)) return nullptr;

    Expect('(');
    if (_ctx.hasError()) return nullptr;

    Node *init = NULL;
    if (_token == TK_LOCAL) {
        init = parseLocalDeclStatement();
        if (_ctx.hasError()) return nullptr;
    }
    else if (_token != ';') {
        init = parseCommaExpr(SQE_REGULAR);
        if (_ctx.hasError()) return nullptr;
    }
    Expect(';');
    if (_ctx.hasError()) return nullptr;

    Expr *cond = NULL;
    if(_token != ';') {
        cond = Expression(SQE_LOOP_CONDITION);
        if (_ctx.hasError()) return nullptr;
    }
    Expect(';');
    if (_ctx.hasError()) return nullptr;

    Expr *mod = NULL;
    if(_token != ')') {
        mod = parseCommaExpr(SQE_REGULAR);
        if (_ctx.hasError()) return nullptr;
    }
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    bool wrapped = false;
    checkBraceIndentationStyle();
    Statement *body = IfLikeBlock(wrapped);
    if (_ctx.hasError()) return nullptr;

    if (!IsEndOfStatement()) {
      reportDiagnostic(DiagnosticsId::DI_STMT_SAME_LINE, "for loop body");
    }

    if (_token != SQUIRREL_EOB && _token != '}') {
      SourceLoc curTok = _lex.tokenStart();
      if (curTok.line != body->lineEnd() && curTok.column > start.column) {
        reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_FMT);
      }
    }

    return newNode<ForStatement>(start, init, cond, mod, body);
}

void SQParser::parseDestructuringFields(DestructuringDecl *destr)
{
    while (_token != '}' && _token != ']' && _token != SQUIRREL_EOB) {
        Id *fieldname = (Id *)Expect(TK_IDENTIFIER);
        if (_ctx.hasError()) return;
        assert(fieldname);
        if (!fieldname)
            break;

        unsigned typeMask = _token == ':' ? parseTypeMask(false) : ~0u;
        if (_ctx.hasError()) return;
        SourceLoc varStart = fieldname->sourceSpan().start;

        Expr *defaultExpr = nullptr;
        if (_token == '=') {
            if (!Lex()) return;
            defaultExpr = Expression(SQE_REGULAR);
            if (_ctx.hasError()) return;
        }

        VarDecl *fieldDecl = newNode<VarDecl>(varStart, fieldname, defaultExpr, /*assignable*/false, /*destructured*/true);
        fieldDecl->setTypeMask(typeMask);
        destr->addDeclaration(fieldDecl);

        if (_token == ',') {
            if (!Lex()) return;
            if (_token == ']' || _token == '}')
                break;
        }
        else if (_token == TK_IDENTIFIER)
            continue;
        else
            break;
    }
}

ForeachStatement* SQParser::parseForEachStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_FOREACH)) return nullptr;

    Expect('(');
    if (_ctx.hasError()) return nullptr;

    Id *idxname = NULL;
    Id *valname = NULL;
    DestructuringDecl *valDestr = NULL;

    auto parseValDestructuring = [this, &valDestr]() -> Id* {
        SQInteger destructurer = _token;
        SourceLoc keywordStart = _lex.tokenStart();
        char buf[32];
        snprintf(buf, sizeof(buf), "@FE_VAL%u", _foreachDestrCounter++);
        Id *surrogateName = newId(buf);
        if (!Lex()) return nullptr; // consume '{' or '['
        valDestr = newNode<DestructuringDecl>(arena(), keywordStart, destructurer == '{' ? DT_TABLE : DT_ARRAY);
        parseDestructuringFields(valDestr);
        if (_ctx.hasError()) return nullptr;
        Expect(destructurer == '{' ? '}' : ']');
        if (_ctx.hasError()) return nullptr;
        surrogateName->setSpanEnd(_prevTokEnd);
        valDestr->setExpression(surrogateName);
        return surrogateName;
    };

    if (_token == '{' || _token == '[') {
        valname = parseValDestructuring();
        if (_ctx.hasError()) return nullptr;
    }
    else {
        valname = (Id *)Expect(TK_IDENTIFIER);
        if (_ctx.hasError()) return nullptr;
        assert(valname);

        if (_token == ',') {
            idxname = valname;
            if (!Lex()) return nullptr;
            if (_token == '{' || _token == '[') {
                valname = parseValDestructuring();
                if (_ctx.hasError()) return nullptr;
            }
            else {
                valname = (Id *)Expect(TK_IDENTIFIER);
                if (_ctx.hasError()) return nullptr;
                assert(valname);
                if (strcmp(idxname->name(), valname->name()) == 0) //-V522
                {
                    _ctx.reportError(valname, "foreach() key and value names are the same: '%s'", valname->name());
                    return nullptr;
                }
            }
        }
    }

    Expect(TK_IN);
    if (_ctx.hasError()) return nullptr;

    Expr *contnr = Expression(SQE_RVALUE);
    if (_ctx.hasError()) return nullptr;
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    bool wrapped = false;
    checkBraceIndentationStyle();
    Statement *body = IfLikeBlock(wrapped);
    if (_ctx.hasError()) return nullptr;

    if (!IsEndOfStatement()) {
      reportDiagnostic(DiagnosticsId::DI_STMT_SAME_LINE, "foreach loop body");
    }

    if (_token != SQUIRREL_EOB && _token != '}') {
      SourceLoc curTok = _lex.tokenStart();
      if (curTok.line != body->lineEnd() && curTok.column > start.column) {
        reportDiagnostic(DiagnosticsId::DI_SUSPICIOUS_FMT);
      }
    }

    if (valDestr) {
        Block *wrap = newNode<Block>(arena(), body->sourceSpan().start);
        wrap->addStatement(valDestr);
        wrap->addStatement(body);
        wrap->setSpanEnd(body->sourceSpan().end);
        body = wrap;
    }

    VarDecl *idxDecl = idxname ? newNode<VarDecl>(idxname->sourceSpan().start, idxname, nullptr, false) : NULL;
    VarDecl *valDecl = valname ? newNode<VarDecl>(valname->sourceSpan().start, valname, nullptr, false) : NULL;

    return newNode<ForeachStatement>(start, idxDecl, valDecl, contnr, body);
}

SwitchStatement* SQParser::parseSwitchStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_SWITCH)) return nullptr;

    Expect('(');
    if (_ctx.hasError()) return nullptr;
    Expr *switchExpr = Expression(SQE_SWITCH);
    if (_ctx.hasError()) return nullptr;
    Expect(')');
    if (_ctx.hasError()) return nullptr;

    checkBraceIndentationStyle();
    Expect('{');
    if (_ctx.hasError()) return nullptr;

    SwitchStatement *switchStmt = newNode<SwitchStatement>(start, arena(), switchExpr);

    while(_token == TK_CASE) {
        if (!Consume(TK_CASE)) return nullptr;

        Expr *cond = Expression(SQE_RVALUE);
        if (_ctx.hasError()) return nullptr;
        Expect(':');
        if (_ctx.hasError()) return nullptr;
        SourceLoc caseBodyStart = _lex.tokenStart();

        checkBraceIndentationStyle();
        Block *body = parseStatements(caseBodyStart);
        if (_ctx.hasError()) return nullptr;
        switchStmt->addCases(cond, body);
    }

    if(_token == TK_DEFAULT) {
        if (!Consume(TK_DEFAULT)) return nullptr;
        Expect(':');
        if (_ctx.hasError()) return nullptr;
        SourceLoc defaultBodyStart = _lex.tokenStart();

        checkBraceIndentationStyle();
        auto *statement = parseStatements(defaultBodyStart);
        if (_ctx.hasError()) return nullptr;
        switchStmt->addDefault(statement);
    }

    switchStmt->setSpanEnd(_lex.currentPos());
    Expect('}');
    if (_ctx.hasError()) return nullptr;

    return switchStmt;
}


LiteralExpr* SQParser::ExpectScalar()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    LiteralExpr *ret = NULL;
    SourceLoc start = _lex.tokenStart();

    switch(_token) {
        case TK_NULL:
            ret = newNode<LiteralExpr>(_lex.tokenSpan());
            break;
        case TK_INTEGER:
            ret = newNode<LiteralExpr>(_lex.tokenSpan(), _lex._nvalue);
            break;
        case TK_FLOAT:
            ret = newNode<LiteralExpr>(_lex.tokenSpan(), _lex._fvalue);
            break;
        case TK_STRING_LITERAL:
            ret = newStringLiteral(_lex._svalue);
            break;
        case TK_TRUE:
        case TK_FALSE:
            ret = newNode<LiteralExpr>(_lex.tokenSpan(), (bool)(_token == TK_TRUE ? 1 : 0));
            break;
        case '-': {
            if (!Lex()) return nullptr;
            SourceSpan span = {start, _lex.currentPos()};
            switch(_token)
            {
            case TK_INTEGER:
                ret = newNode<LiteralExpr>(span, -_lex._nvalue);
            break;
            case TK_FLOAT:
                ret = newNode<LiteralExpr>(span, -_lex._fvalue);
            break;
            default:
                reportError("scalar expected : integer, float");
                return nullptr;
            }
            break;
        }
        default:
            reportError("scalar expected : integer, float, or string");
            return nullptr;
    }

    if (!Lex()) return nullptr;
    return ret;
}


ConstDecl* SQParser::parseConstFunctionExprStmt(bool global, SourceLoc declStart)
{
    SourceLoc funcStart = _lex.tokenStart();

    assert(_token == TK_FUNCTION);
    if (!Lex()) return nullptr;

    FuncAttrFlagsType attr = ParseFunctionAttributes();
    if (_ctx.hasError()) return nullptr;
    Id *funcName = (Id *)Expect(TK_IDENTIFIER);
    if (_ctx.hasError()) return nullptr;
    Expect('(');
    if (_ctx.hasError()) return nullptr;
    FunctionExpr *f = CreateFunction(funcStart, funcName, false);
    if (_ctx.hasError()) return nullptr;
    f->setPure(attr & FATTR_PURE);
    f->setNodiscard(attr & FATTR_NODISCARD);

    // Wrap function in const inline operator
    Expr *constFunc = newNode<UnExpr>(TO_INLINE_CONST, funcStart, f);
    ConstDecl *d = newNode<ConstDecl>(declStart, funcName->name(), constFunc, global); //-V522
    return d;
}

ConstDecl* SQParser::parseConstStatement(bool global, SourceLoc globalStart)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SourceLoc start = globalStart.isValid() ? globalStart : _lex.tokenStart();
    if (!Lex()) return nullptr;

    if (_token == TK_FUNCTION) {
        return parseConstFunctionExprStmt(global, start);
    }

    Id *id = (Id *)Expect(TK_IDENTIFIER);
    if (_ctx.hasError()) return nullptr;

    Expect('=');
    if (_ctx.hasError()) return nullptr;
    Expr *valExpr = Expression(SQE_RVALUE);
    if (_ctx.hasError()) return nullptr;
    ConstDecl *d = newNode<ConstDecl>(start, id->name(), valExpr, global); //-V522

    if (!OptionalSemicolon()) return nullptr;

    return d;
}


EnumDecl* SQParser::parseEnumStatement(bool global, SourceLoc globalStart)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SourceLoc start = globalStart.isValid() ? globalStart : _lex.tokenStart();
    if (!Lex()) return nullptr;
    Id *id = (Id *)Expect(TK_IDENTIFIER);
    if (_ctx.hasError()) return nullptr;

    EnumDecl *decl = newNode<EnumDecl>(arena(), start, id->name(), global); //-V522

    checkBraceIndentationStyle();
    Expect('{');
    if (_ctx.hasError()) return nullptr;

    SQInteger nval = 0;
    while(_token != '}') {
        Id *key = (Id *)Expect(TK_IDENTIFIER);
        if (_ctx.hasError()) return nullptr;

        const char* keyName = key->name(); //-V522
        for (EnumConst& ec : decl->consts())
            if (*keyName == *ec.id && !strcmp(keyName, ec.id)) {
                reportError("duplicate key '%s'", keyName);
                return nullptr;
            }

        LiteralExpr *valExpr = NULL;
        if(_token == '=') {
            // TODO1: should it behave like C does?
            // TODO2: should float and string literal be allowed here?
            if (!Lex()) return nullptr;
            valExpr = ExpectScalar();
            if (_ctx.hasError()) return nullptr;
        }
        else {
            valExpr = newNode<LiteralExpr>(key->sourceSpan(), nval++);
        }

        decl->addConst(keyName, valExpr); //-V522

        if(_token == ',') {
            if (!Lex()) return nullptr;
        }
    }

    decl->setSpanEnd(_lex.currentPos());
    if (!Lex()) return nullptr;

    return decl;
}


TryStatement* SQParser::parseTryCatchStatement()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;

    SourceLoc start = _lex.tokenStart();

    if (!Consume(TK_TRY)) return nullptr;

    checkBraceIndentationStyle();
    Statement *t = parseStatement();
    if (_ctx.hasError()) return nullptr;

    TryStatement *tryStmt = newNode<TryStatement>(start, arena(), t);

    bool sawCatchAll = false;
    do {
        Expect(TK_CATCH);
        if (_ctx.hasError()) return nullptr;
        if (sawCatchAll) {
            reportError("a catch-all clause '(e)' must be the last catch");
            return nullptr;
        }

        Expect('(');
        if (_ctx.hasError()) return nullptr;
        // catch (Type var) when a second identifier follows; catch (var) is the catch-all.
        Id *first = (Id *)Expect(TK_IDENTIFIER);
        if (_ctx.hasError()) return nullptr;
        Id *type = nullptr;
        Id *exid = nullptr;
        if (_token == TK_IDENTIFIER) {
            type = first;
            exid = (Id *)Expect(TK_IDENTIFIER);
            if (_ctx.hasError()) return nullptr;
        }
        else {
            exid = first;
            sawCatchAll = true;
        }
        Expect(')');
        if (_ctx.hasError()) return nullptr;

        if (type) {
            for (auto &c : tryStmt->catches())
                if (c.type && strcmp(c.type->name(), type->name()) == 0) {
                    reportError("duplicate catch type '%s'", type->name());
                    return nullptr;
                }
        }

        checkBraceIndentationStyle();
        Statement *body = parseStatement();
        if (_ctx.hasError()) return nullptr;
        tryStmt->addCatch(type, exid, body);
    } while (_token == TK_CATCH);

    tryStmt->finalize(_prevTokEnd);
    return tryStmt;
}


Id* SQParser::generateSurrogateFunctionName()
{
    char buf[256];
    SQFunctionProto::FormatDerivedName(buf, sizeof(buf), _sourcename ? _sourcename : "unknown", int(_lex._currentline));
    return newId(buf);
}


void SQParser::addExport(const char *name, SourceSpan span)
{
    for (auto &e : _exports)
        if (strcmp(e.first, name) == 0)
            return reportError("duplicate export '%s'", name);
    _exports.push_back({ name, span });
}

void SQParser::addExport(Id *nameId)
{
    addExport(nameId->name(), nameId->sourceSpan());
}

Statement* SQParser::parseExportStatement()
{
    SourceSpan exportSpan = _lex.tokenSpan();
    if (!Lex()) return nullptr;

    switch (_token) {
    case TK_LET:
    case TK_LOCAL: {
        Decl *d = parseLocalDeclStatement();
        if (_ctx.hasError()) return nullptr;
        if (d->op() == TO_VAR) {
            addExport(d->asVarDecl()->nameId());
            if (_ctx.hasError()) return nullptr;
        } else {
            for (VarDecl *v : static_cast<DeclGroup *>(d)->declarations())
            {
                addExport(v->nameId());
                if (_ctx.hasError()) return nullptr;
            }
        }
        return d;
    }
    case TK_FUNCTION:
    case TK_ASYNC: {
        SourceLoc start = _lex.tokenStart();
        bool isAsync = _token == TK_ASYNC;
        if (isAsync) {
            if (!Lex()) return nullptr;
            if (_token != TK_FUNCTION) {
                reportError("expected function");
                return nullptr;
            }
        }
        Decl *d = parseLocalFunctionExprStmt(false, start, isAsync);
        if (_ctx.hasError()) return nullptr;
        addExport(d->asVarDecl()->nameId());
        if (_ctx.hasError()) return nullptr;
        return d;
    }
    case TK_CLASS: {
        Decl *d = parseLocalClassExprStmt(false, _lex.tokenStart());
        if (_ctx.hasError()) return nullptr;
        addExport(d->asVarDecl()->nameId());
        if (_ctx.hasError()) return nullptr;
        return d;
    }
    case TK_CONST: {
        ConstDecl *d = parseConstStatement(false);
        if (_ctx.hasError()) return nullptr;
        addExport(d->name(), d->sourceSpan());
        if (_ctx.hasError()) return nullptr;
        return d;
    }
    case TK_ENUM: {
        EnumDecl *d = parseEnumStatement(false);
        if (_ctx.hasError()) return nullptr;
        addExport(d->name(), d->sourceSpan());
        if (_ctx.hasError()) return nullptr;
        return d;
    }
    default:
        reportError("export can be applied to let, local, function, class, const and enum only");
        return nullptr;
    }
}

void SQParser::appendExportReturn(RootBlock *root)
{
    if (_exports.empty())
        return;

    if (_rootReturn)
        return _ctx.reportError(_rootReturn, "module uses 'export'. it cannot also return a value at top level");

    SourceLoc end = _lex.currentPos();
    TableExpr *table = newNode<TableExpr>(arena(), end);
    for (auto &e : _exports) {
        LiteralExpr *key = newNode<LiteralExpr>(e.second, e.first);
        Id *value = newNode<Id>(e.second, e.first);
        table->addMember(key, value);
    }
    table->setSpanEnd(end);
    root->addStatement(newNode<ReturnStatement>(SourceSpan{ end, end }, table));
}


SQParser::FuncAttrFlagsType SQParser::ParseFunctionAttributes() {
    if (_token != '[')
        return 0;

    if (!Lex()) return 0;

    FuncAttrFlagsType attrVal = 0;
    while (_token != ']') {
        if (_token == TK_IDENTIFIER) {
            FuncAttrFlagsType flag = 0;
            if (strcmp(_lex._svalue, "pure")==0) {
                flag = FATTR_PURE;
            } else if (strcmp(_lex._svalue, "nodiscard")==0) {
                flag = FATTR_NODISCARD;
            } else {
                reportError("expected 'valid attribute name'");
                return 0;
            }
            if (attrVal & flag) {
                reportError("duplicate attribute '%s'", _lex._svalue);
                return 0;
            }
            attrVal |= flag;
        } else {
            reportError("expected 'attribute name'");
            return 0;
        }

        if (!Lex()) return 0;
        if (_token == ',') {
            if (!Lex()) return 0;
        }
    }

    Expect(']');
    if (_ctx.hasError()) return 0;
    return attrVal;
}


FunctionExpr* SQParser::FunctionExp(bool lambda)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SourceLoc start = _lex.tokenStart();
    if (!Lex()) return nullptr;
    FuncAttrFlagsType attr = ParseFunctionAttributes();
    if (_ctx.hasError()) return nullptr;
    Id *funcName = (_token == TK_IDENTIFIER) ? (Id *)Expect(TK_IDENTIFIER) : generateSurrogateFunctionName();
    if (_ctx.hasError()) return nullptr;
    Expect('(');
    if (_ctx.hasError()) return nullptr;

    FunctionExpr *f = CreateFunction(start, funcName, lambda);
    if (_ctx.hasError()) return nullptr;
    f->setPure(attr & FATTR_PURE);
    f->setNodiscard(attr & FATTR_NODISCARD);

    return f;
}


ClassExpr* SQParser::ClassExp(SourceLoc classStart, Expr *key)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    Expr *baseExpr = NULL;
    if (_token == '(') {
      if (!Lex()) return nullptr;
      baseExpr = Expression(SQE_RVALUE);
      if (_ctx.hasError()) return nullptr;
      Expect(')');
      if (_ctx.hasError()) return nullptr;
    }
    checkBraceIndentationStyle();
    Expect('{');
    if (_ctx.hasError()) return nullptr;
    ClassExpr *d = newNode<ClassExpr>(arena(), classStart, key, baseExpr);
    _docObjectStack.push_back(&d->docObject);
    ParseTableOrClass(d, ';','}');
    if (_ctx.hasError()) return nullptr;
    _docObjectStack.pop_back();
    return d;
}


Expr* SQParser::DeleteExpr()
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SourceLoc opStart = _lex.tokenStart();
    if (!Consume(TK_DELETE)) return nullptr;
    Expr *arg = PrefixedExpr();
    if (_ctx.hasError()) return nullptr;
    return newNode<UnExpr>(TO_DELETE, opStart, arg);
}


Expr* SQParser::PrefixIncDec(SQInteger token)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    SourceLoc opStart = _lex.tokenStart();
    SQInteger diff = (token==TK_MINUSMINUS) ? -1 : 1;
    if (!Lex()) return nullptr;
    Expr *arg = PrefixedExpr();
    if (_ctx.hasError()) return nullptr;
    return newNode<IncExpr>(arg, diff, IF_PREFIX, opStart);
}


static bool can_be_type_name(int token)
{
    return token == TK_IDENTIFIER || token == TK_NULL || token == TK_FUNCTION || token == TK_CLASS;
}

unsigned SQParser::parseTypeMask(bool eol_breaks_type_parsing)
{
    unsigned typeMask = 0;
    if (!Lex()) return 0;
    bool requireParen = false;
    if (_token == '(') {
        requireParen = true;
        if (!Lex()) return 0;
    }

    if (!can_be_type_name(_token)) {
        reportError("expected 'TYPE_NAME'");
        return 0;
    }

    while (can_be_type_name(_token)) {
        const char* suggestion = nullptr;
        SQUnsignedInteger32 currentMask = 0;

        const char* name = (_token == TK_IDENTIFIER) ? _lex._svalue :
            (_token == TK_NULL) ? "null" :
            (_token == TK_FUNCTION) ? "function" :
            (_token == TK_CLASS) ? "class" :
            "<not-implemented>";

        bool found = sq_type_string_to_mask(name, currentMask, suggestion);
        if (!found) {
           if (suggestion) {
               reportError("Invalid type name '%s', did you mean '%s'?", name, suggestion);
               return 0;
           }
           else
           {
               reportError("Invalid type name '%s'", name);
               return 0;
           }
        }
        typeMask |= currentMask;
        if (!Lex()) return 0;

        if (_lex._prevtoken == '\n' && eol_breaks_type_parsing && !requireParen)
            break;

        if (_token == '|') {
            if (!Lex()) return 0;
        }
        else
            break;

        if (!can_be_type_name(_token)) {
            reportError("expected 'TYPE_NAME'");
            return 0;
        }
    }

    if (requireParen) {
        Expect(')');
        if (_ctx.hasError()) return 0;
    }

    return typeMask;
}


FunctionExpr* SQParser::CreateFunction(SourceLoc start, Id *name, bool lambda, bool ctor)
{
    NestingChecker nc(this);
    if (_ctx.hasError()) return nullptr;
    FunctionExpr *f = ctor ? newNode<FunctionExpr>(arena(), start, name->name()) : newNode<FunctionExpr>(arena(), start, name);

    SQInteger defparams = 0;

    auto &params = f->parameters();

    while (_token!=')') {
        SourceSpan paramSpan = _lex.tokenSpan();
        if (_token == TK_VARPARAMS) {
            if(defparams > 0)
            {
                reportError("function with default parameters cannot have variable number of parameters");
                return nullptr;
            }
            f->addParameter(paramSpan, "vargv");
            f->setVararg(true);
            params.back()->setVararg();
            if (!Lex()) return nullptr;
            unsigned typeMask = _token == ':' ? parseTypeMask(false) : ~0u;
            if (_ctx.hasError()) return nullptr;
            params.back()->setTypeMask(typeMask);
            if(_token != ')')
            {
                reportError("expected ')'");
                return nullptr;
            }
            break;
        }
        else {
            if (_token == '{' || _token == '[') {
                SourceLoc keywordStart = _lex.tokenStart();
                SQInteger destructurer = _token;
                constexpr int maxLen = 16;
                char buf[maxLen];
                snprintf(buf, maxLen, "@arg%d", int(params.size() + 1));
                Id *surrogateName = newId(buf);

                if (!Lex()) return nullptr; // skip '{' or '['
                DestructuringDecl *destrDecl = newNode<DestructuringDecl>(arena(), keywordStart, destructurer == '{' ? DT_TABLE : DT_ARRAY);
                destrDecl->setExpression(surrogateName);

                parseDestructuringFields(destrDecl);
                if (_ctx.hasError()) return nullptr;

                Expect(destructurer == '{' ? '}' : ']');
                if (_ctx.hasError()) return nullptr;
                if (_ctx.hasError()) return nullptr;
                surrogateName->setSpanEnd(_prevTokEnd);
                destrDecl->setSpanEnd(_prevTokEnd);
                f->addParameter(surrogateName->sourceSpan(), surrogateName->name(), nullptr);
                ParamDecl *p = params.back();
                p->setDestructuring(destrDecl);
                p->setTypeMask(destructurer == '{' ? (_RT_TABLE | _RT_INSTANCE | _RT_CLASS) : (_RT_ARRAY));

            }
            else {
                Id *paramname = (Id *)Expect(TK_IDENTIFIER);
                if (_ctx.hasError()) return nullptr;
                unsigned typeMask = _token == ':' ? parseTypeMask(false) : ~0u;
                if (_ctx.hasError()) return nullptr;
                Expr *defVal = NULL;
                if (_token == '=') {
                    if (!Lex()) return nullptr;
                    defVal = Expression(SQE_RVALUE);
                    if (_ctx.hasError()) return nullptr;
                    defparams++;
                }
                else {
                    if (defparams > 0) {
                        reportError("expected '='");
                        return nullptr;
                    }
                }

                // Use Id's span for parameter name span
                f->addParameter(paramname->sourceSpan(), paramname->name(), defVal); //-V522
                ParamDecl *p = params.back();
                p->setTypeMask(typeMask);
            }

            if(_token == ',') {
                if (!Lex()) return nullptr;
            }
            else if(_token != ')')
            {
                reportError("expected ') or ,'");
                return nullptr;
            }
        }
    }

    Expect(')');
    if (_ctx.hasError()) return nullptr;
    unsigned resultTypeMask = _token == ':' ? parseTypeMask(false) : ~0u;
    if (_ctx.hasError()) return nullptr;

    Block *body = NULL;

    _docObjectStack.push_back(&f->docObject);

    if (lambda) {
        Expr *expr = Expression(SQE_REGULAR);
        if (_ctx.hasError()) return nullptr;
        SourceSpan exprSpan = expr->sourceSpan();
        // For lambda, use expression span as the synthetic "return" span
        ReturnStatement *retStmt = newNode<ReturnStatement>(exprSpan, expr);
        retStmt->setIsLambda();
        body = newNode<Block>(arena(), exprSpan.start);
        body->addStatement(retStmt);
        body->setSpanEnd(exprSpan.end);
    }
    else {
        if (_token != '{') {
            reportError("expected '{'");
            return nullptr;
        }
        checkBraceIndentationStyle();
        body = (Block *)parseStatement(false);
        if (_ctx.hasError()) return nullptr;
    }

    _docObjectStack.pop_back();

    f->setBody(body);

    f->setSourceName(_sourcename);
    f->setLambda(lambda);
    f->setResultTypeMask(resultTypeMask);

    return f;
}


ImportStmt* SQParser::parseImportStatement()
{
    // Reuse lexer for the specific import syntax

    SourceLoc start = _lex.tokenStart();
    ImportStmt *importStmt = nullptr;

    const char *keyword = _lex._svalue;

    if (strcmp(keyword, "from") == 0) {
        // from "module" import x, y, z
        if (!Lex()) return nullptr;

        if (_token != TK_STRING_LITERAL) {
            reportError("expected 'module name'");
            return nullptr;
        }

        const char *moduleName = copyString(_lex._svalue);
        if (!Lex()) return nullptr;

        if (_token != TK_IDENTIFIER || strcmp(_lex._svalue, "import") != 0) {
            reportError("expected 'import'");
            return nullptr;
        }
        if (!Lex()) return nullptr;

        importStmt = newNode<ImportStmt>(arena(), start, moduleName, nullptr);
        importStmt->nameCol = _lex.tokenStart().column;
        importStmt->aliasCol = _lex.tokenStart().column;

        // Parse import list: x, y, z as foo, *
        do {
            SQModuleImportSlot slot{};

            if (_token != '*' && _token != TK_IDENTIFIER) {
                reportError("expected 'identifier or *'");
                return nullptr;
            }

            bool isWildcard = (_token == '*');

            slot.name = copyString(isWildcard ? "*" : _lex._svalue);
            SourceLoc slotLoc = _lex.tokenStart();
            slot.line = slotLoc.line;
            slot.column = slotLoc.column;
            if (!Lex()) return nullptr;

            // Check for an alias
            if (_token == TK_IDENTIFIER && strcmp(_lex._svalue, "as") == 0) {
                if (!Lex()) return nullptr;
                if (_token != TK_IDENTIFIER) {
                    reportError("expected 'identifier'");
                    return nullptr;
                }
                if (isWildcard) {
                    reportError("cannot rename *");
                    return nullptr;
                }
                slot.alias = copyString(_lex._svalue);
                if (!Lex()) return nullptr;
            }

            importStmt->slots.push_back(slot);

            if (_token == ',') {
                if (!Lex()) return nullptr;
            }
            else
                break;
        } while (true);

    } else if (strcmp(keyword, "import") == 0) {
        // import "module" [as alias]
        if (!Lex()) return nullptr;

        if (_token != TK_STRING_LITERAL) {
            reportError("expected 'module name string'");
            return nullptr;
        }

        const char *moduleName = copyString(_lex._svalue);
        int32_t nameCol = _lex.tokenStart().column;
        int32_t aliasCol = nameCol;
        if (!Lex()) return nullptr;

        const char *moduleAlias = nullptr;
        if (_token == TK_IDENTIFIER && strcmp(_lex._svalue, "as") == 0) {
            if (!Lex()) return nullptr;
            if (_token != TK_IDENTIFIER) {
                reportError("expected 'identifier'");
                return nullptr;
            }
            moduleAlias = copyString(_lex._svalue);
            aliasCol = _lex.tokenStart().column;
            if (!Lex()) return nullptr;
        }

        importStmt = newNode<ImportStmt>(arena(), start, moduleName, moduleAlias);
        importStmt->nameCol = nameCol;
        importStmt->aliasCol = aliasCol;
    }

    if (importStmt)
        importStmt->setSpanEnd(_prevTokEnd);

    return importStmt;
}

} // namespace SQCompilation
