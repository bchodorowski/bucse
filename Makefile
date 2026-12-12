CC=gcc -O2 -DFUSE_USE_VERSION=34
CFLAGS=`pkg-config fuse3 --cflags | sed "s/-I/-isystem/g"` `pkg-config json-c --cflags` -Wall -pedantic
LIBS=`pkg-config fuse3 --libs` `pkg-config json-c --libs` -lpthread -lssl -lcrypto -lssh -larchive

all: bucse-mount bucse-init tests/bucseEncrypt

bucse-mount: bucse-mount.o \
	destinations/dest.o \
	destinations/actionFiles.o \
	destinations/dest_local.o \
	destinations/dest_ssh.o \
	encryption/encr.o \
	encryption/encr_none.o \
	encryption/encr_aes.o \
	encryption/encr_aesGcm.o \
	dynarray.o \
	filesystem.o \
	actions.o \
	time.o \
	conf.o \
	passphrase.o \
	log.o \
	cache.o \
	tar.o \
	fuseLoop.o \
	operations/operations.o \
	operations/getattr.o \
	operations/flush.o \
	operations/readdir.o \
	operations/open.o \
	operations/create.o \
	operations/release.o \
	operations/read.o \
	operations/write.o \
	operations/unlink.o \
	operations/mkdir.o \
	operations/rmdir.o \
	operations/truncate.o \
	operations/utimens.o \
	operations/rename.o \
	operations/statfs.o \
	operations/init.o
	$(CC) -o bucse-mount $(CFLAGS) bucse-mount.o \
		destinations/dest.o \
		destinations/actionFiles.o \
		destinations/dest_local.o \
		destinations/dest_ssh.o \
		encryption/encr.o \
		encryption/encr_none.o \
		encryption/encr_aes.o \
		encryption/encr_aesGcm.o \
		dynarray.o \
		filesystem.o \
		actions.o \
		time.o \
		conf.o \
		passphrase.o \
		log.o \
		cache.o \
		tar.o \
		fuseLoop.o \
		operations/operations.o \
		operations/getattr.o \
		operations/flush.o \
		operations/readdir.o \
		operations/open.o \
		operations/create.o \
		operations/release.o \
		operations/read.o \
		operations/write.o \
		operations/unlink.o \
		operations/mkdir.o \
		operations/rmdir.o \
		operations/truncate.o \
		operations/utimens.o \
		operations/rename.o \
		operations/statfs.o \
		operations/init.o \
		$(LIBS)

bucse-mount.o: bucse-mount.c \
	destinations/dest.h \
	destinations/actionFiles.h \
	encryption/encr.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	conf.h \
	passphrase.h \
	log.h \
	cache.h \
	tar.h \
	time.h \
	fuseLoop.h \
	operations/operations.h \
	operations/getattr.h \
	operations/flush.h \
	operations/readdir.h \
	operations/open.h \
	operations/create.h \
	operations/release.h \
	operations/read.h \
	operations/write.h \
	operations/unlink.h \
	operations/mkdir.h \
	operations/rmdir.h \
	operations/truncate.h \
	operations/utimens.h \
	operations/rename.h \
	operations/statfs.h \
	operations/init.h
	$(CC) -c bucse-mount.c $(CFLAGS)

# fuse_loop_cfg_set_max_threads() needs libfuse 3.12
fuseLoop.o: fuseLoop.c \
	fuseLoop.h
	$(CC) -c fuseLoop.c $(CFLAGS) `pkg-config fuse3 --atleast-version=3.12 && echo -DHAVE_FUSE_LOOP_CFG`

destinations/dest.o: destinations/dest.c \
	log.h \
	destinations/dest.h
	$(CC) -c destinations/dest.c -o destinations/dest.o $(CFLAGS)

destinations/actionFiles.o: destinations/actionFiles.c \
	log.h \
	conf.h \
	destinations/dest.h \
	destinations/actionFiles.h
	$(CC) -c destinations/actionFiles.c -o destinations/actionFiles.o $(CFLAGS)

destinations/dest_local.o: destinations/dest_local.c \
	log.h \
	conf.h \
	destinations/dest.h \
	destinations/actionFiles.h
	$(CC) -c destinations/dest_local.c -o destinations/dest_local.o $(CFLAGS)

destinations/dest_ssh.o: destinations/dest_ssh.c \
	log.h \
	conf.h \
	destinations/dest.h \
	destinations/actionFiles.h
	$(CC) -c destinations/dest_ssh.c -o destinations/dest_ssh.o $(CFLAGS)

encryption/encr.o: encryption/encr.c \
	log.h \
	encryption/encr.h
	$(CC) -c encryption/encr.c -o encryption/encr.o $(CFLAGS)

encryption/encr_none.o: encryption/encr_none.c \
	encryption/encr.h
	$(CC) -c encryption/encr_none.c -o encryption/encr_none.o $(CFLAGS)

encryption/encr_aes.o: encryption/encr_aes.c \
	log.h \
	conf.h \
	encryption/encr.h
	$(CC) -c encryption/encr_aes.c -o encryption/encr_aes.o $(CFLAGS)

encryption/encr_aesGcm.o: encryption/encr_aesGcm.c \
	log.h \
	conf.h \
	encryption/encr.h
	$(CC) -c encryption/encr_aesGcm.c -o encryption/encr_aesGcm.o $(CFLAGS)

dynarray.o: dynarray.c \
	log.h \
	dynarray.h
	$(CC) -c dynarray.c -o dynarray.o $(CFLAGS)

filesystem.o: filesystem.c \
	log.h \
	dynarray.h \
	filesystem.h
	$(CC) -c filesystem.c -o filesystem.o $(CFLAGS)

actions.o: actions.c \
	actions.h \
	dynarray.h \
	filesystem.h \
	log.h \
	time.h
	$(CC) -c actions.c -o actions.o $(CFLAGS)

time.o: time.c \
	time.h
	$(CC) -c time.c -o time.o $(CFLAGS)

conf.o: conf.c \
	conf.h
	$(CC) -c conf.c -o conf.o $(CFLAGS)

passphrase.o: passphrase.c \
	conf.h \
	log.h \
	passphrase.h
	$(CC) -c passphrase.c -o passphrase.o $(CFLAGS)

log.o: log.c \
	conf.h \
	log.h
	$(CC) -c log.c -o log.o $(CFLAGS)

cache.o: cache.c \
	log.h \
	dynarray.h \
	cache.h
	$(CC) -c cache.c -o cache.o $(CFLAGS)

tar.o: tar.c \
	log.h \
	tar.h
	$(CC) -c tar.c -o tar.o $(CFLAGS)

operations/operations.o: operations/operations.c \
	operations/operations.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	destinations/dest.h \
	log.h \
	cache.h \
	conf.h \
	encryption/encr.h
	$(CC) -c operations/operations.c -o operations/operations.o $(CFLAGS)

operations/getattr.o: operations/getattr.c \
	operations/getattr.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	log.h \
	conf.h \
	operations/operations.h
	$(CC) -c operations/getattr.c -o operations/getattr.o $(CFLAGS)

operations/flush.o: operations/flush.c \
	operations/flush.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	destinations/dest.h \
	encryption/encr.h \
	operations/operations.h
	$(CC) -c operations/flush.c -o operations/flush.o $(CFLAGS)

operations/readdir.o: operations/readdir.c \
	operations/readdir.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	operations/operations.h
	$(CC) -c operations/readdir.c -o operations/readdir.o $(CFLAGS)

operations/open.o: operations/open.c \
	operations/open.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/open.c -o operations/open.o $(CFLAGS)

operations/create.o: operations/create.c \
	operations/create.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h \
	operations/open.h \
	operations/flush.h
	$(CC) -c operations/create.c -o operations/create.o $(CFLAGS)

operations/release.o: operations/release.c \
	operations/release.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	log.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/release.c -o operations/release.o $(CFLAGS)

operations/read.o: operations/read.c \
	operations/read.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/read.c -o operations/read.o $(CFLAGS)

operations/write.o: operations/write.c \
	operations/write.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	log.h \
	conf.h \
	time.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/write.c -o operations/write.o $(CFLAGS)

operations/unlink.o: operations/unlink.c \
	operations/unlink.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/unlink.c -o operations/unlink.o $(CFLAGS)

operations/mkdir.o: operations/mkdir.c \
	operations/mkdir.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h
	$(CC) -c operations/mkdir.c -o operations/mkdir.o $(CFLAGS)

operations/rmdir.o: operations/rmdir.c \
	operations/rmdir.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h
	$(CC) -c operations/rmdir.c -o operations/rmdir.o $(CFLAGS)

operations/truncate.o: operations/truncate.c \
	operations/truncate.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	log.h \
	conf.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/truncate.c -o operations/truncate.o $(CFLAGS)

operations/utimens.o: operations/utimens.c \
	operations/utimens.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/operations.h \
	operations/flush.h
	$(CC) -c operations/utimens.c -o operations/utimens.o $(CFLAGS)

operations/rename.o: operations/rename.c \
	operations/rename.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	time.h \
	log.h \
	conf.h \
	operations/mkdir.h \
	operations/rmdir.h \
	operations/flush.h \
	operations/operations.h
	$(CC) -c operations/rename.c -o operations/rename.o $(CFLAGS)

operations/statfs.o: operations/statfs.c \
	operations/statfs.h \
	log.h \
	destinations/dest.h
	$(CC) -c operations/statfs.c -o operations/statfs.o $(CFLAGS)

operations/init.o: operations/init.c \
	operations/init.h \
	dynarray.h \
	filesystem.h \
	actions.h \
	operations/operations.h
	$(CC) -c operations/init.c -o operations/init.o $(CFLAGS)

bucse-init: bucse-init.o \
	conf.o \
	passphrase.o \
	log.o \
	time.o \
	destinations/dest.o \
	destinations/actionFiles.o \
	destinations/dest_local.o \
	destinations/dest_ssh.o \
	encryption/encr.o \
	encryption/encr_none.o \
	encryption/encr_aes.o \
	encryption/encr_aesGcm.o
	$(CC) -o bucse-init $(CFLAGS) bucse-init.o \
		conf.o \
		passphrase.o \
		log.o \
		time.o \
		destinations/dest.o \
		destinations/actionFiles.o \
		destinations/dest_local.o \
		destinations/dest_ssh.o \
		encryption/encr.o \
		encryption/encr_none.o \
		encryption/encr_aes.o \
		encryption/encr_aesGcm.o \
		$(LIBS)

bucse-init.o: bucse-init.c \
	conf.h \
	passphrase.h \
	log.h \
	time.h \
	destinations/dest.h \
	encryption/encr.h
	$(CC) -c bucse-init.c $(CFLAGS)

# test helper: encrypts test data for a repository
tests/bucseEncrypt: tests/bucseEncrypt.o \
	conf.o \
	passphrase.o \
	log.o \
	encryption/encr.o \
	encryption/encr_none.o \
	encryption/encr_aes.o \
	encryption/encr_aesGcm.o
	$(CC) -o tests/bucseEncrypt $(CFLAGS) tests/bucseEncrypt.o \
		conf.o \
		passphrase.o \
		log.o \
		encryption/encr.o \
		encryption/encr_none.o \
		encryption/encr_aes.o \
		encryption/encr_aesGcm.o \
		$(LIBS)

tests/bucseEncrypt.o: tests/bucseEncrypt.c \
	conf.h \
	log.h \
	passphrase.h \
	encryption/encr.h
	$(CC) -c tests/bucseEncrypt.c -o tests/bucseEncrypt.o $(CFLAGS)

clean:
	-rm -f bucse-mount bucse-mount.o \
		destinations/dest.o \
		destinations/actionFiles.o \
		destinations/dest_local.o \
		destinations/dest_ssh.o \
		encryption/encr.o \
		encryption/encr_none.o \
		encryption/encr_aes.o \
		encryption/encr_aesGcm.o \
		dynarray.o \
		filesystem.o \
		actions.o \
		time.o \
		conf.o \
		passphrase.o \
		log.o \
		cache.o \
		tar.o \
		fuseLoop.o \
		operations/operations.o \
		operations/getattr.o \
		operations/flush.o \
		operations/readdir.o \
		operations/open.o \
		operations/create.o \
		operations/release.o \
		operations/read.o \
		operations/write.o \
		operations/unlink.o \
		operations/mkdir.o \
		operations/rmdir.o \
		operations/truncate.o \
		operations/utimens.o \
		operations/rename.o \
		operations/statfs.o \
		operations/init.o \
		bucse-init bucse-init.o \
		tests/bucseEncrypt tests/bucseEncrypt.o
