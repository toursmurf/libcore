🇺🇸 libcore Examples Guide

This directory contains 58 practical example codes demonstrating the usage and architecture of each module in the libcore framework. All examples strictly adhere to the ARC (Automatic Reference Counting) memory management rules.

🌐 Network & EventLoop

arc_echo_server.c / arc_echo_client.c: Basic TCP Echo server and client implementation.

arc_udp_server.c / arc_udp_client.c: Data transmission examples using UDP sockets.

arc_unix_server.c / arc_unix_client.c: Unix Domain Socket usage for Inter-Process Communication (IPC).

arc_reactor_tcp_unix_server.c: A multiplexing server handling both TCP and Unix sockets simultaneously using the EventLoop.

arc_event_test.c: A TCP echo server built on the EventLoop.

arc_reactor_multi_server.c: A high-performance Reactor pattern demo that processes various communication protocols non-blocking on a single EventLoop thread.

arc_chat_server.c: An EventLoop-based WebSocket chat server supporting multiple connections and broadcasting.

arc_ssl_test.c: Connects to HTTPS sites with the SSL client. Needs internet access.

🌍 HTTP & Web

arc_hello_web.c: The smallest web server example.

arc_basic_web.c: Web server basics: GET, POST, dynamic :id, query, form and JSON.

arc_http_client_test.c: HttpClient checks for redirects, cookies and JSON POST. Needs internet access.

arc_test_http_sendfile.c: Regression tests for MIME types, HTTP response framing and object reuse.

arc_path_validator_test.c: Checks how PathValidator judges normal and attack paths.

arc_text_encoder_test.c: Tests for HTML escaping and URL encoding/decoding.

arc_board_template_engine_test.c: Renders variables and lists with HTML escaping using the template engine.

arc_webpage_crawler.c: Fetches one URL and prints its HTTP/HTTPS response.

arc_naver_news.c: Collects news pages in parallel with HttpClient and ThreadPool. Needs internet access.

📡 SNMP

arc_core_snmp_bulk_test.c: SNMP v1 GetNext and v2c GetBulk.

arc_core_snmp_walk_test.c: SNMP v2c Walk.

arc_snmp_parallel_walk.c: Walks several devices at the same time with ThreadPool.

🗄️ Data Structures & Collections

arc_hashmap_arraylist_hashtable_test.c: Integration test for data manipulation and ARC ownership management in core collections (HashMap, ArrayList, Hashtable).

arc_arraylist_test_v3.c: ArrayList regression tests, including changes made inside callbacks and use from several threads.

arc_vector_test.c / arc_list_test.c / arc_linkedlist_test.c: Validation of dynamic arrays (Vector) and doubly/singly linked lists.

arc_queue_test.c / arc_stack_test.c: Tests for FIFO Queue and LIFO Stack collections.

arc_tree_test.c / arc_btree_test.c: Data sorting and search validation for Binary Search Tree (BST) and B-Tree.

arc_byte_buffer_test.c: Binary manipulation and endianness processing test using Java NIO-style ByteBuffer.

arc_ringbuffer_test.c: A high-performance RingBuffer communication example optimized for multi-threaded environments.

⚙️ System & Core Logic

arc_thread_test.c: Verification of the POSIX thread wrapper (Thread).

arc_app_context_main.c: Demo of application lifecycle management, Dependency Injection (DI), and Service Registry via AppContext.

arc_config_test.c: INI configuration file loading and Config module parsing test.

arc_scheduler_system_monitor.c: A demo that periodically monitors system resources using the Scheduler.

arc_scheduler_integration_sentinel.c: A Sentinel process example combining advanced timers and schedulers.

arc_cron_shared_primitive_Integrated.c: An integrated example of the AsyncFile, CronScheduler, SharedMemory (IPC), and Primitive Wrapper modules.

arc_cron_v21_verify.c: Verification tests for CronScheduler expressions, lifetime and shutdown.

arc_cron_f2_race.c: Checks that only one of several threads can register a job with the same name.

arc_process_agent.c: A monitoring agent that reports process status over HTTP.

📁 File, Data & Utilities

arc_file_system_test.c: File system manipulation using Path, File, and Directory objects, along with FileWatcher (Linux inotify) monitoring test.

arc_json_test.c: Validation of the built-in JSON parser and serialization/deserialization (ObjectMapper) features.

arc_json_test_v2.c: JSON tests for control characters, UTF-8, number precision and strict grammar.

arc_log_exception_integration_test.c: Integrated demo of file/console loggers, AsyncLogger, and ErrorCode-based Exception handling.

arc_crypto_integration_test.c: Integrated validation of OpenSSL-based AES encryption/decryption, SHA hashing, and Base64 encoding/decoding.

arc_mysql_test.c: MySQL/MariaDB client integration, SQL query execution, and transaction rollback/commit test.

arc_regex_test.c: Test for the regular expression matching features within the String object.

arc_datetime_regex_locale_test.c: Tests for the DateTime, Regex and Locale modules.

arc_string_builder_test.c: Tests for building strings with StringBuilder.

🚀 Integration Demos & Clients

all_test_v2.c: The most comprehensive, enterprise-grade integration test suite that links all 40+ modules of the libcore framework to verify integrity and memory leaks (Valgrind).

arc_news_crawler.c: A practical web crawler application demo combining socket communication, string processing, and data structures.

kakaotalk.html / icq.html: Client pages for trying the chat server in a browser.

arc_board_server.c: 3RDB (MySQL / PostgreSQL / SQLITE)  Web Board Demo Server Program.

arc_pixel_server.c: Server for the real-time RED vs BLUE multiplayer pixel game.

arc_toos_type_server.c: Server for the real-time multiplayer typing game.

compare_raw_vs_libcore.c: Compares the performance of a raw epoll/kqueue server and a libcore server.
