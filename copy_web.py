Import("env")
import os, shutil

def copy_factory(source, target, env):
    src = os.path.join(env.subst("$BUILD_DIR"), "firmware.factory.bin")
    dst = os.path.join(env.subst("$PROJECT_DIR"), "web", "firmware.factory.bin")
    if os.path.exists(src):
        shutil.copyfile(src, dst)
        print("Copied firmware.factory.bin to web/")

env.AddPostAction("buildprog", copy_factory)
