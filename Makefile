# ==========================================
# [1] 시스템 의존성 및 버전 자동 감지
# ==========================================
UNAME_S		:= $(shell uname -s 2>/dev/null || echo Windows_NT)
OS_INFO		:= $(shell if [ -f /etc/os-release ]; then grep '^PRETTY_NAME=' /etc/os-release 2>/dev/null | cut -d '"' -f 2; else uname -srm; fi)
KERNEL_INFO	:= $(shell uname -r 2>/dev/null || echo "Unknown")
HAS_URING	:= $(shell pkg-config --exists liburing 2>/dev/null && echo 1 || echo 0)
OPENSSL_VER	:= $(shell pkg-config --modversion openssl 2>/dev/null || echo "Unknown")

# 🚨 V1.8.2 M1 Lock-in: io_uring 자동 감지 활성화 (epoll 강제 고정 해제)
# v1.7.2 policy: Linux backend is epoll only
# HAS_URING	:= 0

# ==========================================
# MariaDB / MySQL 동적 판별
# ==========================================
MARIADB_VER_RAW	:= $(shell pkg-config --modversion libmariadb 2>/dev/null)
ifeq ($(MARIADB_VER_RAW),)
    MARIADB_STR	= not found
    HAVE_MYSQL	:= 0
else
    MARIADB_STR	= $(MARIADB_VER_RAW)
    HAVE_MYSQL	:= 1
endif

# ==========================================
# PostgreSQL 동적 판별 (Rocky Linux / PGDG 대응)
# ==========================================
POSTGRES_VER_RAW := $(shell pkg-config --modversion libpq 2>/dev/null)
ifeq ($(POSTGRES_VER_RAW),)
    # pkg-config 실패 시 pg_config 직접 찾기 (/usr/pgsql-* 경로 포함)
    PG_CONFIG_EXE := $(shell command -v pg_config 2>/dev/null || ls /usr/pgsql-*/bin/pg_config 2>/dev/null | tail -n 1)
    ifneq ($(PG_CONFIG_EXE),)
        POSTGRES_STR := $(shell $(PG_CONFIG_EXE) --version | sed 's/PostgreSQL //')
        HAVE_PGSQL	:= 1
        PG_INC_DIR	:= $(shell $(PG_CONFIG_EXE) --includedir)
        PG_LIB_DIR	:= $(shell $(PG_CONFIG_EXE) --libdir)
    else
        POSTGRES_STR = not found
        HAVE_PGSQL	:= 0
    endif
else
    POSTGRES_STR = $(POSTGRES_VER_RAW)
    HAVE_PGSQL	:= 1
endif

# ==========================================
# SQLite 동적 판별
# ==========================================
SQLITE_VER_RAW	:= $(shell pkg-config --modversion sqlite3 2>/dev/null)
ifeq ($(SQLITE_VER_RAW),)
    SQLITE_STR	= not found
    HAVE_SQLITE	:= 0
else
    SQLITE_STR	= $(SQLITE_VER_RAW)
    HAVE_SQLITE	:= 1
endif

# ==========================================
# 디렉토리 및 컴파일러 설정
# ==========================================
CC		= gcc
SRC_DIR		= src
INC_DIR		= include
LIB_DIR		= lib
TEST_DIR	= tests
EXAMPLE_DIR	= examples
BIN_DIR		= bin

# ==========================================
# [2] CI 검증 대상 단위 테스트 명시
# ==========================================
CORE_TESTS	= \
  arc_file_system_test \
  arc_ringbuffer_test \
  arc_tree_test \
  arc_datetime_regex_locale_test \
  arc_vector_test \
  arc_stack_test \
  arc_string_builder_test \
  arc_text_encoder_test \
  arc_json_test \
  arc_config_test \
  arc_crypto_integration_test \
  arc_cron_shared_primitive_Integrated \
  arc_log_exception_integration_test \
  arc_queue_test \
  arc_thread_test \
  arc_http_client_test \
  arc_path_validator_test \
  arc_list_test \
  arc_regex_test \
  arc_linkedlist_test \
  arc_byte_buffer_test \
  arc_btree_test \
  all_test_v2

HEAVY_TESTS	= \
  arc_news_crawler \
  compare_raw_vs_libcore

CI_TESTS	= $(CORE_TESTS) $(HEAVY_TESTS)

# 외부 사이트에 접속하는 시험의 기능 실패만 판정에서 뺀다 (시험이름:종료코드).
# 다른 종료 코드와 검사기(ASan/UBSan/TSan/Valgrind) 보고는 여기서도 FAIL이다.
NET_EXPECT	= arc_http_client_test:255

# ==========================================
# [3] 공통 CFLAGS 및 LIBS
# ==========================================
# 경고 = 에러 게이트 (기본 ON). 최신 컴파일러에서 새 경고로 막히면: make WERROR=0
WERROR		?= 1

CFLAGS		= -Wall -Wextra -Wunused-value -pthread -I$(INC_DIR)
LIBS		= -lcurl -lssl -lcrypto

ifeq ($(WERROR),1)
    CFLAGS	+= -Werror
    WERROR_STR	= ON (-Werror)
else
    WERROR_STR	= OFF
endif

# ==========================================
# DB backend 컴파일 플래그 주입
# ==========================================
ifeq ($(HAVE_MYSQL),1)
    CFLAGS	+= -DHAVE_MYSQL
endif
ifeq ($(HAVE_PGSQL),1)
    CFLAGS	+= -DHAVE_PGSQL
endif
ifeq ($(HAVE_SQLITE),1)
    CFLAGS	+= -DHAVE_SQLITE
endif

ifeq ($(UNAME_S), Linux)
    LIBS	+= -lrt
    ifeq ($(HAVE_MYSQL),1)
        CFLAGS	+= -I/usr/include/mysql -I/usr/include/mysql/mysql
    endif
    ifeq ($(HAVE_PGSQL),1)
        ifdef PG_INC_DIR
            CFLAGS	+= -I$(PG_INC_DIR)
            LIBS	+= -L$(PG_LIB_DIR)
        else
            CFLAGS	+= $(shell pkg-config --cflags libpq 2>/dev/null || echo "-I/usr/include/postgresql")
            LIBS	+= $(shell pkg-config --libs-only-L libpq 2>/dev/null)
        endif
    endif
    LIBS	+= -L/usr/lib64/
endif

ifeq ($(HAVE_MYSQL),1)
    LIBS	+= -lmariadb
endif
ifeq ($(HAVE_PGSQL),1)
    LIBS	+= -lpq
endif
ifeq ($(HAVE_SQLITE),1)
    LIBS	+= -lsqlite3
endif

# ==========================================
# [4] 환경별 컴파일 옵션
# ==========================================
ifeq ($(UNAME_S), Linux)
    TARGET_OS	= Linux
    ifeq ($(HAS_URING),1)
        # 🚨 V1.8.2 Fix: 소스의 매크로와 완벽 일치하도록 플래그 맵핑 수정
        CFLAGS	+= -DLIBCORE_ENABLE_IOURING
        LIBS	+= -luring
        BACKEND_STR = io_uring
    else
        BACKEND_STR = epoll
    endif
else ifeq ($(UNAME_S), Darwin)
    TARGET_OS	= macOS
    BACKEND_STR	= kqueue
    CFLAGS	+= -DLIBCORE_USE_KQUEUE
    BREW_OPENSSL := $(shell brew --prefix openssl 2>/dev/null)
    ifneq ($(BREW_OPENSSL),)
        CFLAGS	+= -I$(BREW_OPENSSL)/include
        LIBS	+= -L$(BREW_OPENSSL)/lib
    endif
    ifeq ($(HAVE_MYSQL),1)
        BREW_MARIADB := $(shell brew --prefix mariadb-connector-c 2>/dev/null)
        ifneq ($(BREW_MARIADB),)
            CFLAGS	+= -I$(BREW_MARIADB)/include/mariadb
            LIBS	+= -L$(BREW_MARIADB)/lib/mariadb -L$(BREW_MARIADB)/lib
        endif
    endif
    ifeq ($(HAVE_PGSQL),1)
        BREW_POSTGRES := $(shell brew --prefix libpq 2>/dev/null)
        ifneq ($(BREW_POSTGRES),)
            CFLAGS	+= -I$(BREW_POSTGRES)/include
            LIBS	+= -L$(BREW_POSTGRES)/lib
        endif
    endif
    ifeq ($(HAVE_SQLITE),1)
        BREW_SQLITE := $(shell brew --prefix sqlite 2>/dev/null)
        ifneq ($(BREW_SQLITE),)
            CFLAGS	+= -I$(BREW_SQLITE)/include
            LIBS	+= -L$(BREW_SQLITE)/lib
        endif
    endif
else ifneq (,$(findstring MINGW,$(UNAME_S))$(findstring MSYS,$(UNAME_S))$(findstring CYGWIN,$(UNAME_S)))
    TARGET_OS	= Windows
    BACKEND_STR	= IOCP
    CFLAGS	+= -DLIBCORE_USE_IOCP
    LIBS	+= -lws2_32 -lmswsock
else ifeq ($(OS), Windows_NT)
    TARGET_OS	= Windows
    BACKEND_STR	= IOCP
    CFLAGS	+= -DLIBCORE_USE_IOCP
    LIBS	+= -lws2_32 -lmswsock
else
    TARGET_OS	= $(UNAME_S)
    BACKEND_STR	= Unknown
endif

# ==========================================
# [5] 빌드 모드 및 Sanitizer 선택
#     DEBUG=1 USE_ASAN=1 → ASan/UBSan
#     DEBUG=1 USE_TSAN=1 → TSan
#     DEBUG=1            → Valgrind용
#     (ASan과 TSan은 함께 켤 수 없음)
# ==========================================
DEBUG    ?= 0
USE_ASAN ?= 0
USE_TSAN ?= 0

ifeq ($(USE_ASAN)$(USE_TSAN),11)
    $(error USE_ASAN=1 and USE_TSAN=1 cannot be used together)
endif

ifeq ($(DEBUG),1)
    MODE_STR = Debug (-O0 -g)
    CFLAGS  += -O0 -g
    ifeq ($(USE_ASAN),1)
        SANITIZER_STR = ON (ASan, UBSan)
        CFLAGS  += -fsanitize=address,undefined
    else ifeq ($(USE_TSAN),1)
        SANITIZER_STR = ON (TSan)
        CFLAGS  += -fsanitize=thread
    else
        SANITIZER_STR = OFF (Valgrind Ready)
    endif
else
    MODE_STR      = Release (-O2)
    SANITIZER_STR = OFF
    CFLAGS       += -O2 -D_FORTIFY_SOURCE=2 -fstack-protector-strong
endif

# ==========================================
# Banner
# ==========================================
$(info =========================================)
$(info  libcore Build Configuration (v1.8.3))
$(info =========================================)
$(info  Target OS  : $(TARGET_OS))
$(info  OS Info    : $(OS_INFO))
$(info  Kernel     : $(KERNEL_INFO))
$(info  Compiler   : $(CC))
$(info  Backend    : $(BACKEND_STR))
$(info  OpenSSL    : $(OPENSSL_VER))
$(info  MariaDB    : $(MARIADB_STR))
$(info  PostgreSQL : $(POSTGRES_STR))
$(info  SQLite     : $(SQLITE_STR))
$(info  HAVE_MYSQL : $(HAVE_MYSQL))
$(info  HAVE_PGSQL : $(HAVE_PGSQL))
$(info  HAVE_SQLITE: $(HAVE_SQLITE))
$(info  Sanitizer  : $(SANITIZER_STR))
$(info  Werror     : $(WERROR_STR))
$(info  Mode       : $(MODE_STR))
$(info =========================================)
$(info )

SRCS		= $(wildcard $(SRC_DIR)/*.c)
OBJS		= $(SRCS:.c=.o)
OBJ_COUNT	= $(words $(OBJS))
EXAMPLE_SRCS	= $(wildcard $(EXAMPLE_DIR)/*.c)
EXAMPLE_BINS	= $(EXAMPLE_SRCS:.c=)
EX_COUNT	= $(words $(EXAMPLE_BINS))
HDRS		= $(wildcard $(INC_DIR)/*.h)

.PHONY: all clean clean_bin clean_soft test examples ci check_asan check_tsan check_valgrind ci-asan ci-tsan ci-valgrind

all: $(LIB_DIR)/libcore.a
	@echo "-----------------------------------------"
	@echo " Objects : $(OBJ_COUNT)"
	@echo " Library : $(LIB_DIR)/libcore.a"
	@echo "-----------------------------------------"

# 헤더가 바뀌면 전부 다시 빌드한다
$(OBJS) $(EXAMPLE_BINS): $(HDRS)

$(LIB_DIR)/libcore.a: $(OBJS)
	@mkdir -p $(LIB_DIR)
	@ar rcs $@ $(OBJS)
	@echo "✅ libcore.a 빌드 완료!"

$(SRC_DIR)/%.o: $(SRC_DIR)/%.c
	$(CC) $(CFLAGS) -c $< -o $@

test: $(LIB_DIR)/libcore.a
	@mkdir -p $(TEST_DIR)
	@$(CC) $(CFLAGS) $(EXAMPLE_DIR)/all_test_v2.c $(LIB_DIR)/libcore.a $(LIBS) -o $(TEST_DIR)/run_test -lm
	@echo "🔥 테스트 실행!"
	@./$(TEST_DIR)/run_test

examples: $(EXAMPLE_BINS)
	@echo "-----------------------------------------"
	@echo " Examples: $(EX_COUNT) 개 빌드 완료"
	@echo "-----------------------------------------"
	@echo " 모든 예제 컴파일 완벽 성공!"

$(EXAMPLE_DIR)/%: $(EXAMPLE_DIR)/%.c $(LIB_DIR)/libcore.a
	@echo "🛠️  Building 예제: $@"
	$(CC) $(CFLAGS) $< $(LIB_DIR)/libcore.a $(LIBS) -o $@ -lm

check_asan:
	@echo "🔍 ASan/UBSan 설치 여부 확인..."
	@echo "int main(){return 0;}" | $(CC) -fsanitize=address,undefined -x c - -o /dev/null 2>/dev/null; \
	if [ $$? -ne 0 ]; then \
	   echo "❌ [ERROR] libasan, libubsan이 없습니다 (dnf install libasan libubsan)"; \
	   exit 1; \
	fi

check_tsan:
	@echo "🔍 TSan 설치 여부 확인..."
	@echo "int main(){return 0;}" | $(CC) -fsanitize=thread -x c - -o /dev/null 2>/dev/null; \
	if [ $$? -ne 0 ]; then \
	   echo "❌ [ERROR] libtsan이 없습니다 (dnf install libtsan)"; \
	   exit 1; \
	fi

check_valgrind:
	@if [ "$(UNAME_S)" = "Darwin" ]; then \
	   echo "❌ [ERROR] macOS에서는 Valgrind 단계를 지원하지 않습니다 (Linux에서 실행하십시오)"; \
	   exit 1; \
	fi
	@echo "🔍 Valgrind 설치 여부 확인..."
	@if ! command -v valgrind > /dev/null; then \
	   echo "❌ [ERROR] Valgrind가 없습니다 (dnf install valgrind)"; \
	   exit 1; \
	fi

# ==========================================
# [6] CI 실행부
# ==========================================
SAN_REPORT	= ERROR: AddressSanitizer|ERROR: LeakSanitizer|runtime error: |WARNING: ThreadSanitizer|FATAL: ThreadSanitizer
# libcore.supp: OpenSSL이 직접 할당해 끝까지 들고 있는 메모리(reachable)만 제외한다
VALGRIND_RUN	= valgrind --quiet --leak-check=full --show-leak-kinds=all \
		  --errors-for-leak-kinds=all --suppressions=libcore.supp --error-exitcode=99

# $(1) 이름  $(2) bin 하위 폴더  $(3) 시험 목록  $(4) make 옵션
define CI_BUILD
@rm -rf $(BIN_DIR)/$(2)
@mkdir -p $(BIN_DIR)/$(2)/logs
@$(MAKE) clean_soft > /dev/null
@$(MAKE) examples DEBUG=1 $(4) > /dev/null || (echo "❌ $(1)용 빌드 실패!" && exit 1)
@for t in $(3); do install -m 755 $(EXAMPLE_DIR)/$$t $(BIN_DIR)/$(2)/ || exit 1; done
endef

# $(1) 이름  $(2) bin 하위 폴더  $(3) 시험 목록  $(4) 실행 명령 앞부분
define CI_RUN
@PASS=0; SAN=0; FUNC=0; NET=0; START=$$(date +%s); \
for t in $(3); do \
   LOG=$(BIN_DIR)/$(2)/logs/$$t.log; \
   printf "▶ %-40s " $$t; \
   $(4) ./$(BIN_DIR)/$(2)/$$t > $$LOG 2>&1; RC=$$?; \
   grep -qE '$(SAN_REPORT)' $$LOG; G=$$?; \
   if [ $$RC -eq 99 ] || [ $$G -eq 0 ]; then \
      printf "\033[31m[FAIL] $(1) 검출 (exit %d)\033[0m  %s\n" $$RC $$LOG; SAN=$$((SAN+1)); \
   elif [ $$G -ne 1 ]; then \
      printf "\033[31m[FAIL] 로그 검사 실패 (exit %d)\033[0m  %s\n" $$RC $$LOG; FUNC=$$((FUNC+1)); \
   elif [ $$RC -eq 0 ]; then \
      printf "\033[32m[PASS] $(1)\033[0m\n"; PASS=$$((PASS+1)); \
   else \
      case " $(NET_EXPECT) " in \
      *" $$t:$$RC "*) printf "\033[33m[NET ] 시험 실패, 판정 제외 (exit %d)\033[0m  %s\n" $$RC $$LOG; NET=$$((NET+1));; \
      *) printf "\033[31m[FAIL] 시험 실패 (exit %d)\033[0m  %s\n" $$RC $$LOG; FUNC=$$((FUNC+1));; \
      esac; \
   fi; \
done; \
echo $$NET > $(BIN_DIR)/$(2)/net_fail; \
ELAPSED=$$(($$(date +%s) - START)); \
echo "$(1) 결과 | PASS: $$PASS  검출: $$SAN  시험 실패: $$FUNC  NET 실패: $$NET | $$((ELAPSED/60))분 $$((ELAPSED%60))초"; \
[ $$((SAN+FUNC)) -eq 0 ]
endef

ci-asan: check_asan
	$(call CI_BUILD,ASan,asan,$(CI_TESTS),USE_ASAN=1 USE_TSAN=0)
	$(call CI_RUN,ASan,asan,$(CI_TESTS),)

ci-tsan: check_tsan
	$(call CI_BUILD,TSan,tsan,$(CI_TESTS),USE_ASAN=0 USE_TSAN=1)
	$(call CI_RUN,TSan,tsan,$(CI_TESTS),)

ci-valgrind: check_valgrind
	$(call CI_BUILD,Valgrind,valgrind,$(CORE_TESTS),USE_ASAN=0 USE_TSAN=0)
	$(call CI_RUN,Valgrind,valgrind,$(CORE_TESTS),$(VALGRIND_RUN))

# 한 단계가 실패해도 나머지를 끝까지 돌리고 마지막에 판정한다
ci:
	@rm -f $(BIN_DIR)/*/net_fail; \
	A=PASS; T=PASS; V=PASS; START=$$(date +%s); \
	$(MAKE) ci-asan || A=FAIL; \
	$(MAKE) ci-tsan || T=FAIL; \
	if [ "$(UNAME_S)" = "Darwin" ]; then V="SKIP (macOS)"; \
	else $(MAKE) ci-valgrind || V=FAIL; fi; \
	NET=$$(cat $(BIN_DIR)/*/net_fail 2>/dev/null | awk '{n+=$$1} END {print n+0}'); \
	ELAPSED=$$(($$(date +%s) - START)); \
	echo ""; \
	echo "=========================================================="; \
	echo " CI 종합 | ASan: $$A | TSan: $$T | Valgrind: $$V | $$((ELAPSED/60))분 $$((ELAPSED%60))초"; \
	echo "=========================================================="; \
	case "$$A$$T$$V" in *FAIL*) echo "❌ CI 실패. 로그: $(BIN_DIR)/<단계>/logs/"; exit 1;; esac; \
	if [ $$NET -ne 0 ]; then echo "✅ 실행한 단계 모두 통과 (NET 실패 $${NET}건은 판정에서 제외)"; \
	else echo "✅ 실행한 단계 모두 통과"; fi

clean_bin:
	@rm -rf $(BIN_DIR)
	@echo "🧹 bin 폴더(격리 구역) 삭제 완료!"

clean_soft:
	@rm -f $(SRC_DIR)/*.o
	@rm -f $(LIB_DIR)/libcore.a
	@rm -f $(TEST_DIR)/run_test
	@rm -f $(EXAMPLE_BINS)

clean: clean_bin clean_soft
	@echo "🧹 전체 클린 완료!"
