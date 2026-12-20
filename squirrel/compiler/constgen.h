#pragma once

#include "ast.h"
#include "opcodes.h"
#include "compilationcontext.h"

struct SQFuncState;

namespace SQCompilation {

class ConstGenVisitor : public Visitor {
private:
    SQCompilationContext &_ctx;
    SQVM *_vm;
    SQFuncState *_fs;
    CodeGenVisitor &_codegen;

    SQObjectPtr _result;
    SQObjectPtr _call_target; //< must null it in every node visit and assign the container in get operations
    Expr *_callee = nullptr; //< a slot read finds a type method only as a callee, as _OP_PREPCALL does
    bool _ranCall = false;

public:
    ConstGenVisitor(SQVM *vm, SQFuncState *fs, SQCompilationContext &ctx, CodeGenVisitor &codegen)
        : _ctx(ctx), _fs(fs), _vm(vm), _codegen(codegen)
    {
    }

public:
    virtual ~ConstGenVisitor() {}

    void  process(Expr *expr, SQObjectPtr &out);
    bool ranCall() const { return _ranCall; }

    virtual void visitNode(Node *node) { node->visitChildren(this); }

    virtual void visitExpr(Expr *expr) { visitNode(expr); }
    virtual void visitUnExpr(UnExpr *expr);
    virtual void visitBinExpr(BinExpr *expr);
    virtual void visitTerExpr(TerExpr *expr);
    virtual void visitCallExpr(CallExpr *expr);
    virtual void visitId(Id *id);
    virtual void visitAccessExpr(AccessExpr *expr) { reportUnsupported(expr, "access expression"); }
    virtual void visitGetFieldExpr(GetFieldExpr *expr);
    virtual void visitSetFieldExpr(SetFieldExpr *expr) { reportUnsupported(expr, "set field expression"); }
    virtual void visitGetSlotExpr(GetSlotExpr *expr);
    virtual void visitSetSlotExpr(SetSlotExpr *expr) { reportUnsupported(expr, "set slot expression"); }
    virtual void visitRootTableAccessExpr(RootTableAccessExpr *expr) { reportUnsupported(expr, "root table access expression"); }

    virtual void visitLiteralExpr(LiteralExpr *expr);

    virtual void visitIncExpr(IncExpr *expr) { reportUnsupported(expr, "increment expression"); }

    virtual void visitArrayExpr(ArrayExpr *expr);
    virtual void visitTableExpr(TableExpr *tbl);
    virtual void visitClassExpr(ClassExpr *cls) { visitTableExpr(cls); }
    virtual void visitFunctionExpr(FunctionExpr *f);

    virtual void visitCommaExpr(CommaExpr *expr) { reportUnsupported(expr, "comma expression"); }

    virtual void visitStmt(Statement *stmt) { reportUnsupported(stmt, "statement"); }
    virtual void visitBlock(Block *block) { reportUnsupported(block, "block statement"); }
    virtual void visitIfStatement(IfStatement *ifstmt) { reportUnsupported(ifstmt, "if statement"); }
    virtual void visitLoopStatement(LoopStatement *loop) { reportUnsupported(loop, "loop statement"); }
    virtual void visitWhileStatement(WhileStatement *loop) { reportUnsupported(loop, "while statement"); }
    virtual void visitDoWhileStatement(DoWhileStatement *loop) { reportUnsupported(loop, "do-while statement"); }
    virtual void visitForStatement(ForStatement *loop) { reportUnsupported(loop, "for statement"); }
    virtual void visitForeachStatement(ForeachStatement *loop) { reportUnsupported(loop, "foreach statement"); }
    virtual void visitSwitchStatement(SwitchStatement *swtch) { reportUnsupported(swtch, "switch statement"); }
    virtual void visitTryStatement(TryStatement *tr) { reportUnsupported(tr, "try statement"); }
    virtual void visitTerminateStatement(TerminateStatement *term) { reportUnsupported(term, "terminate statement"); }
    virtual void visitReturnStatement(ReturnStatement *ret) { reportUnsupported(ret, "return statement"); }
    virtual void visitYieldStatement(YieldStatement *yld) { reportUnsupported(yld, "yield statement"); }
    virtual void visitThrowStatement(ThrowStatement *thr) { reportUnsupported(thr, "throw statement"); }
    virtual void visitJumpStatement(JumpStatement *jmp) { reportUnsupported(jmp, "jump statement"); }
    virtual void visitBreakStatement(BreakStatement *jmp) { reportUnsupported(jmp, "break statement"); }
    virtual void visitContinueStatement(ContinueStatement *jmp) { reportUnsupported(jmp, "continue statement"); }
    virtual void visitExprStatement(ExprStatement *estmt) { reportUnsupported(estmt, "expression statement"); }
    virtual void visitEmptyStatement(EmptyStatement *empty) { reportUnsupported(empty, "empty statement"); }

    virtual void visitDecl(Decl *decl) { reportUnsupported(decl, "declaration"); }
    virtual void visitValueDecl(ValueDecl *decl) { reportUnsupported(decl, "value declaration"); }
    virtual void visitVarDecl(VarDecl *decl) { reportUnsupported(decl, "variable declaration"); }
    virtual void visitParamDecl(ParamDecl *decl) { reportUnsupported(decl, "parameter declaration"); }
    virtual void visitConstDecl(ConstDecl *cnst) { visitDecl(cnst); }
    virtual void visitEnumDecl(EnumDecl *enm) { visitDecl(enm); }
    virtual void visitDeclGroup(DeclGroup *grp) { visitDecl(grp); }
    virtual void visitDestructuringDecl(DestructuringDecl  *destruct) { visitDecl(destruct); }

    virtual void visitDirectiveStatement(DirectiveStmt *dir) { reportUnsupported(dir, "directive statement"); }

private:
    void reportUnsupported(Node *n, const char *type);
    void reportGeneralError(Node *n, const char *msg);
    void reportDuplicateKey(Node *n, const SQObjectPtr &key);
    void reportLookupError(Node *n, const char *what);
    SQObjectPtr convertLiteral(LiteralExpr *lit);
};

} // namespace SQCompilation
