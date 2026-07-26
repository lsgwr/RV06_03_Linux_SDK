# 修复 build.sh root configure 错误

- **Session**: `calm-pixel` (`ses_076d6b8d2ffe3mvJ7Ho1ekwt1t`)
- **Directory**: `/root/code/RV06_03_Linux_SDK`
- **Created**: 2026-07-22 09:30:11 UTC
- **Updated**: 2026-07-22 09:32:09 UTC
- **Model**: `{"id":"deepseek-v4-pro","providerID":"deepseek"}`
- **Agent**: `build`
- **Tokens**: input=8816 output=488 reasoning=534
- **Cost**: $0.004851

---

## User
执行build.sh报错如下，帮我修复下configure: error: you should not run configure as root (set FORCE_UNSAFE_CONFIGURE=1 in environment to bypass this check)
See `config.log' for more details
make[1]: *** [package/pkg-generic.mk:273: /root/code/RV06_03_Linux_SDK/sysdrv/source/buildroot/buildroot-2024.02.10/output/build/host-tar-1.34/.stamp_configured] Error 1
make[1]: Leaving directory '/root/code/RV06_03_Linux_SDK/sysdrv/source/buildroot/buildroot-2024.02.10'
make: *** [Makefile:568: buildroot] Error 2
make: Leaving directory '/root/code/RV06_03_Linux_SDK/sysdrv'
[build.sh:error] Running build_rootfs failed!
[build.sh:error] exit code 2 from line 679:
[build.sh:info]     make rootfs -C ${SDK_SYSDRV_DIR} 


## Assistant (mode: `build`) [`deepseek/deepseek-v4-pro`]

---

<details>
<summary>Thinking</summary>

The user is getting a build error when running `build.sh`. The error is that `configure` refuses to run as root. The fix is to set `FORCE_UNSAFE_CONFIGURE=1` in the environment.

I need to find where in `build.sh` the build is invoked and add the environment variable. Let me look at the error message:

```
configure: error: you should not run configure as root (set FORCE_UNSAFE_CONFIGURE=1 in environment to bypass this check)
```

The error comes from line 679 of `build.sh`:
```
make rootfs -C ${SDK_SYSDRV_DIR}
```

I should add `FORCE_UNSAFE_CONFIGURE=1` to the environment when running this command, or better yet, export it before the build. Let me look at build.sh to understand the context.

</details>


**Tool: `read`** (call: `call_00_lfCi`, status: `completed`)

Input:
```json
{
  "filePath": "/root/code/RV06_03_Linux_SDK/build.sh",
  "offset": 670,
  "limit": 20
}
```

Output:
```
<path>/root/code/RV06_03_Linux_SDK/build.sh</path>
<type>file</type>
<content>
670: 		KERNEL_CFG=${RK_KERNEL_DEFCONFIG} \
671: 		KERNEL_CFG_FRAGMENT=${RK_KERNEL_DEFCONFIG_FRAGMENT}
672: 
673: 	finish_build
674: }
675: 
676: function build_rootfs(){
677: 	check_config RK_BOOT_MEDIUM || return 0
678: 
679: 	make rootfs -C ${SDK_SYSDRV_DIR}
680: 
681: 	finish_build
682: }
683: 
684: function buildroot_menuconfig(){
685: 	check_config RK_BOOT_MEDIUM || return 0
686: 
687: 	make buildroot_menuconfig -C ${SDK_SYSDRV_DIR}
688: 
689: 	finish_build

(Showing lines 670-689 of 2498. Use offset=690 to continue.)
</content>
```



> Tokens: in:7869 out:90 reason:177 | Cost: $0.003655

---



## Assistant (mode: `build`) [`deepseek/deepseek-v4-pro`]

---

<details>
<summary>Thinking</summary>

The issue is clear. The build is running as root and `configure` refuses. I need to add `FORCE_UNSAFE_CONFIGURE=1` to the environment. The best place is either:

1. At the top of `build.sh` as an export
2. In the `build_rootfs` function itself
3. In the Makefile that's called

Let me check if there's a better place - maybe near the top of build.sh where environment variables are set.

Actually, the cleanest approach is to export it in the `build_rootfs` function right before the make command. Or I could look at the sysdrv Makefile.

Let me also check the top of build.sh to see if there's a pattern for setting build environment variables.

</details>


**Tool: `read`** (call: `call_00_zOLV`, status: `completed`)

Input:
```json
{
  "filePath": "/root/code/RV06_03_Linux_SDK/build.sh",
  "limit": 30,
  "offset": 1
}
```

Output:
```
<path>/root/code/RV06_03_Linux_SDK/build.sh</path>
<type>file</type>
<content>
1: #!/bin/bash
2: set -eE
3: 
4: export LC_ALL=C
5: export LD_LIBRARY_PATH=
6: RECORD_IFS="$IFS"
7: 
8: function unset_env_config_rk()
9: {
10: 	local tmp_file=`mktemp`
11: 	env | grep -oh "^RK_.*=" > $tmp_file || true
12: 	source $tmp_file
13: 	rm -f $tmp_file
14: }
15: unset_env_config_rk
16: 
17: ################################################################################
18: # Global Variable Configure
19: ################################################################################
20: _FDS="\\ \n"
21: cmd=`realpath $0`
22: COMMON_DIR=`dirname $cmd`
23: PROJECT_TOP_DIR=$(realpath $COMMON_DIR/)
24: SDK_ROOT_DIR=$(realpath $COMMON_DIR/..)
25: SDK_SYSDRV_DIR=${SDK_ROOT_DIR}/sysdrv
26: SDK_MEDIA_DIR=${SDK_ROOT_DIR}/media
27: SDK_APP_DIR=${PROJECT_TOP_DIR}/app
28: BOARD_CONFIG=$SDK_ROOT_DIR/.BoardConfig.mk
29: TARGET_PRODUCT_DIR=${PROJECT_TOP_DIR}/cfg
30: GLOBAL_ROOT_FILESYSTEM_NAME=rootfs

(Showing lines 1-30 of 2498. Use offset=31 to continue.)
</content>
```



> Tokens: in:326 out:90 reason:159 cache_r:8064 | Cost: $0.000388

---



## Assistant (mode: `build`) [`deepseek/deepseek-v4-pro`]

---

<details>
<summary>Thinking</summary>

The simplest fix is to add `export FORCE_UNSAFE_CONFIGURE=1` near the other export statements at the top of `build.sh`. This is a common pattern for Buildroot when building as root.

Let me add it after line 5 (the existing export).

</details>


**Tool: `edit`** (call: `call_00_3f1S`, status: `completed`)

Input:
```json
{
  "filePath": "/root/code/RV06_03_Linux_SDK/build.sh",
  "oldString": "export LC_ALL=C\nexport LD_LIBRARY_PATH=",
  "newString": "export LC_ALL=C\nexport LD_LIBRARY_PATH=\nexport FORCE_UNSAFE_CONFIGURE=1"
}
```

Output:
```
Edit applied successfully.
```



> Tokens: in:424 out:126 reason:57 cache_r:8576 | Cost: $0.000375

---



> Patch `8a362d24`: /root/code/RV06_03_Linux_SDK/project/build.sh



## Assistant (mode: `build`) [`deepseek/deepseek-v4-pro`]

---

<details>
<summary>Thinking</summary>

Done. The fix is straightforward: added `export FORCE_UNSAFE_CONFIGURE=1` at the top of `build.sh` to bypass the `configure` check that prevents building as root.

</details>


已在 `build.sh:6` 添加 `export FORCE_UNSAFE_CONFIGURE=1`。Buildroot 不允许以 root 身份运行 configure，这个环境变量会绕过该检查。重新运行 `build.sh` 即可。


> Tokens: in:110 out:51 reason:41 cache_r:9088 | Cost: $0.000161

---



## User
以root身份运行会有什么潜在问题？


## Assistant (mode: `build`) [`deepseek/deepseek-v4-pro`]

---

<details>
<summary>Thinking</summary>

The user is asking about the potential issues of running as root. This is a general knowledge question. Buildroot's configure refuses to run as root because:

1. A misbehaving `make install` or configure script could overwrite system files
2. It's a safety precaution - building software shouldn't require root privileges
3. The resulting filesystem may have incorrect ownership (all files owned by root:root instead of proper user/group)

I should keep the answer brief and relevant.

</details>


主要是两个风险：

1. **误覆盖系统文件** — 构建脚本中的 `make install` 如果路径写错（如 `DESTDIR` 未正确设置），可能直接安装到 `/usr`、`/lib` 等系统目录，覆盖系统关键文件。
2. **文件权限异常** — 生成的 rootfs 中所有文件 owner 都是 `root:root`，丢失了正常的 uid/gid 映射。

在容器或专用构建环境中以 root 构建属于常见操作，风险可控，所以用 `FORCE_UNSAFE_CONFIGURE=1` 跳过检查是安全的。


> Tokens: in:87 out:131 reason:100 cache_r:9216 | Cost: $0.000272

---


