#include <clang/AST/ASTConsumer.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Rewrite/Core/Rewriter.h>
#include <clang/Tooling/CommonOptionsParser.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/Support/CommandLine.h>
#include <string>
#include <vector>

using namespace clang;
using namespace clang::tooling;

static llvm::cl::OptionCategory TracerCategory("cpp-tracer options");

struct TrackedVar {
    std::string name;
    bool isPointer;
    bool isReference;
    bool isArray;
    uint64_t arraySize;
};

class TraceASTVisitor : public RecursiveASTVisitor<TraceASTVisitor> {
public:
    explicit TraceASTVisitor(ASTContext* Context, Rewriter& R)
        : Context(Context), TheRewriter(R) {}

    // 1. При вход във функция вмъкваме __trace_enter_func и регистрираме параметрите (вкл. референции!)
    bool VisitFunctionDecl(FunctionDecl* Func) {
        if (!Func->hasBody() || !Context->getSourceManager().isInMainFile(Func->getLocation()))
            return true;

        activeVars.clear();
        for (ParmVarDecl* Param : Func->parameters()) {
            addVarToTracked(Param);
        }

        Stmt* Body = Func->getBody();
        SourceLocation StartLoc = Body->getBeginLoc().getLocWithOffset(1);
        unsigned Line = Context->getSourceManager().getSpellingLineNumber(Func->getLocation());

        std::string EnterCall = "\n    __trace_enter_func(\"" + Func->getNameAsString() + "\", " + std::to_string(Line) + ");";
        if (!activeVars.empty()) {
            EnterCall += "\n    __trace_step(" + std::to_string(Line) + ", " + buildTraceArgs() + ");";
        }
        TheRewriter.InsertTextAfter(StartLoc, EnterCall);
        return true;
    }

    // 2. Следим декларациите на локални променливи, указатели, референции и масиви
    bool VisitDeclStmt(DeclStmt* DS) {
        if (!Context->getSourceManager().isInMainFile(DS->getBeginLoc()))
            return true;

        for (Decl* D : DS->decls()) {
            if (auto* VD = dyn_cast<VarDecl>(D)) {
                addVarToTracked(VD);
            }
        }

        insertTraceAfterStmt(DS);
        return true;
    }

    // 3. След всяко присвояване (напр. x = 5, p = new int(10), *p = 20) вмъкваме стъпка
    bool VisitBinaryOperator(BinaryOperator* BO) {
        if (!Context->getSourceManager().isInMainFile(BO->getBeginLoc()))
            return true;
        if (BO->isAssignmentOp()) {
            insertTraceAfterStmt(BO);
        }
        return true;
    }

    // 4. След инкрементиране/декрементиране (p++, i++)
    bool VisitUnaryOperator(UnaryOperator* UO) {
        if (!Context->getSourceManager().isInMainFile(UO->getBeginLoc()))
            return true;
        if (UO->isIncrementDecrementOp()) {
            insertTraceAfterStmt(UO);
        }
        return true;
    }

    // 5. След delete или delete[] вмъкваме стъпка, за да се отчете освобождаването в Heap-а
    bool VisitCXXDeleteExpr(CXXDeleteExpr* DE) {
        if (!DE || !Context->getSourceManager().isInMainFile(DE->getBeginLoc()))
            return true;
        insertTraceAfterStmt(DE);
        return true;
    }

    // 6. При изход от функция
    bool VisitReturnStmt(ReturnStmt* RS) {
        if (!Context->getSourceManager().isInMainFile(RS->getBeginLoc()))
            return true;
        TheRewriter.InsertTextBefore(RS->getBeginLoc(), "{ __trace_exit_func(); ");
        SourceLocation EndLoc = Lexer::findLocationAfterToken(RS->getEndLoc(), tok::semi, Context->getSourceManager(), Context->getLangOpts(), false);
        if (EndLoc.isValid()) {
            TheRewriter.InsertTextAfter(EndLoc, " }");
        }
        return true;
    }

private:
    ASTContext* Context;
    Rewriter& TheRewriter;
    std::vector<TrackedVar> activeVars;

    void addVarToTracked(VarDecl* VD) {
        if (VD->getNameAsString().empty()) return;
        QualType QT = VD->getType();
        TrackedVar TV;
        TV.name = VD->getNameAsString();
        TV.isPointer = QT->isPointerType();
        TV.isReference = QT->isReferenceType();
        TV.isArray = QT->isConstantArrayType();
        TV.arraySize = 0;

        if (TV.isArray) {
            if (const auto* CAT = Context->getAsConstantArrayType(QT)) {
                TV.arraySize = CAT->getSize().getZExtValue();
            }
        }
        activeVars.push_back(TV);
    }

    std::string buildTraceArgs() {
        std::string Args;
        for (size_t i = 0; i < activeVars.size(); ++i) {
            const auto& v = activeVars[i];
            if (v.isArray) {
                Args += "TRACE_ARR(" + v.name + ", " + std::to_string(v.arraySize) + ")";
            } else if (v.isPointer) {
                Args += "TRACE_PTR(" + v.name + ")";
            } else if (v.isReference) {
                Args += "TRACE_REF(" + v.name + ")";
            } else {
                Args += "TRACE_VAR(" + v.name + ")";
            }
            if (i + 1 < activeVars.size()) Args += ", ";
        }
        return Args;
    }

    void insertTraceAfterStmt(Stmt* S) {
        SourceManager& SM = Context->getSourceManager();
        const LangOptions& LO = Context->getLangOpts();
        unsigned Line = SM.getSpellingLineNumber(S->getEndLoc());

        SourceLocation EndLoc = S->getEndLoc();
        Token Tok;
        if (!Lexer::getRawToken(EndLoc, Tok, SM, LO, true) && Tok.is(tok::semi)) {
            EndLoc = Lexer::getLocForEndOfToken(EndLoc, 0, SM, LO);
        } else {
            EndLoc = Lexer::findLocationAfterToken(EndLoc, tok::semi, SM, LO, false);
        }

        if (EndLoc.isInvalid()) return;

        std::string Args = buildTraceArgs();
        std::string TraceCall = "\n    __trace_step(" + std::to_string(Line) + (Args.empty() ? "" : ", " + Args) + ");";
        TheRewriter.InsertTextAfter(EndLoc, TraceCall);
    }
};

class TraceASTConsumer : public ASTConsumer {
public:
    explicit TraceASTConsumer(ASTContext* Context, Rewriter& R)
        : Visitor(Context, R) {}

    void HandleTranslationUnit(ASTContext& Context) override {
        Visitor.TraverseDecl(Context.getTranslationUnitDecl());
    }

private:
    TraceASTVisitor Visitor;
};

class TraceFrontendAction : public ASTFrontendAction {
public:
    void EndSourceFileAction() override {
        SourceManager& SM = TheRewriter.getSourceMgr();
        llvm::outs() << "#include \"/drive/tracer_runtime.hpp\"\n";
        TheRewriter.getEditBuffer(SM.getMainFileID()).write(llvm::outs());
    }

    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance& CI, StringRef file) override {
        TheRewriter.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
        return std::make_unique<TraceASTConsumer>(&CI.getASTContext(), TheRewriter);
    }

private:
    Rewriter TheRewriter;
};

int main(int argc, const char** argv) {
    auto ExpectedParser = CommonOptionsParser::create(argc, argv, TracerCategory);
    if (!ExpectedParser) {
        llvm::errs() << ExpectedParser.takeError();
        return 1;
    }
    ClangTool Tool(ExpectedParser->getCompilations(), ExpectedParser->getSourcePathList());
    return Tool.run(newFrontendActionFactory<TraceFrontendAction>().get());
}
