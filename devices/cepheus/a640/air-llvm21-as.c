// SPDX-License-Identifier: MIT
// Host-only llvm-as subset for the coverage_fs probe. Keep the module's AIR
// triple and layout. The Clang driver would retarget the IR to the host.
#include <llvm-c/Analysis.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm/Config/llvm-config.h>
#include <stdio.h>
#include <string.h>

#if LLVM_VERSION_MAJOR != 21
#error "Use LLVM 21 for this AIR fixture"
#endif

int main(int argc, char **argv)
{
    if (argc != 4 || strcmp(argv[2], "-o")) {
        fprintf(stderr, "usage: %s coverage.ll -o output.bc|-\n", argv[0]);
        return 2;
    }

    LLVMContextRef context = LLVMContextCreate();
    LLVMMemoryBufferRef input;
    LLVMModuleRef module = NULL;
    char *message = NULL;
    int status = 1;
    if (LLVMCreateMemoryBufferWithContentsOfFile(argv[1], &input, &message) ||
        LLVMParseIRInContext(context, input, &module, &message) ||
        LLVMVerifyModule(module, LLVMReturnStatusAction, &message)) {
        fprintf(stderr, "%s\n", message ? message : "invalid IR");
        goto done;
    }
    LLVMValueRef entry = LLVMGetNamedFunction(module, "coverage_fs");
    if (strcmp(LLVMGetTarget(module), "air64-apple-ios16.5.0") ||
        !*LLVMGetDataLayoutStr(module) || !entry || LLVMIsDeclaration(entry) ||
        LLVMGetNamedMetadataNumOperands(module, "air.version") != 1 ||
        LLVMGetNamedMetadataNumOperands(module, "air.language_version") != 1 ||
        LLVMGetNamedMetadataNumOperands(module, "air.fragment") != 1) {
        fprintf(stderr, "expected the iOS 16.5 coverage_fs AIR module\n");
        goto done;
    }
    status = !strcmp(argv[3], "-") ? LLVMWriteBitcodeToFD(module, 1, 0, 1)
                                   : LLVMWriteBitcodeToFile(module, argv[3]);
    if (status)
        fprintf(stderr, "cannot write %s\n", argv[3]);
done:
    if (message)
        LLVMDisposeMessage(message);
    if (module)
        LLVMDisposeModule(module);
    LLVMContextDispose(context);
    return status;
}
