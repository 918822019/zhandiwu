package db

import (
	"crypto/sha1" // 仅用于 RFC 6070 的历史测试向量，账号密码始终使用 SHA-256。
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"hash"
	"strings"
	"testing"
)

// RFC 6070 给出了 SHA-1 的已知答案。另用 RFC 7914 第 11 节核对实际使用的 SHA-256。
// 两组都覆盖多块拼接，含零字节的输入还能发现把密码误当成以零结尾字符串的错误。
func TestPBKDF2Vectors(t *testing.T) {
	for _, tc := range []struct {
		name           string
		hash           func() hash.Hash
		password, salt string
		rounds         int
		want           string
	}{
		{"RFC6070_1", sha1.New, "password", "salt", 1, "0c60c80f961f0e71f3a9b524af6012062fe037a6"},
		{"RFC6070_2", sha1.New, "password", "salt", 2, "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957"},
		{"RFC6070_4096", sha1.New, "password", "salt", 4096, "4b007901b765489abead49d926f721d065a429c1"},
		{"RFC6070_long", sha1.New, "passwordPASSWORDpassword", "saltSALTsaltSALTsaltSALTsaltSALTsalt", 4096,
			"3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038"},
		{"RFC6070_NUL", sha1.New, "pass\x00word", "sa\x00lt", 4096, "56fa6aa75548099dcc37d7f03425e0c3"},
		{"RFC7914_1", sha256.New, "passwd", "salt", 1,
			"55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc" +
				"49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783"},
		{"RFC7914_80000", sha256.New, "Password", "NaCl", 80000,
			"4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56" +
				"a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			got := pbkdf2Key(tc.hash, []byte(tc.password), []byte(tc.salt), tc.rounds, len(tc.want)/2)
			if hex.EncodeToString(got) != tc.want {
				t.Fatalf("got %x, want %s", got, tc.want)
			}
		})
	}
}

// 测试首、中、尾各改一字节都被拒绝。恒定时间由标准库的 ConstantTimeCompare 保证，不靠容易波动的计时断言。
func TestPasswordDigestComparison(t *testing.T) {
	const password = "中文\x00password"
	stored, err := newPasswordHash(password)
	if err != nil || !passwordMatches(stored, password) {
		t.Fatalf("valid hash rejected: %v", err)
	}
	salt, digest, ok := strings.Cut(strings.TrimPrefix(stored, "pbkdf2_sha256$100000$"), "$")
	if !ok || len(salt) != 32 || len(digest) != 64 {
		t.Fatal("incorrect storage format")
	}
	for _, index := range []int{0, 16, 31} {
		data, err := hex.DecodeString(digest)
		if err != nil {
			t.Fatal(err)
		}
		data[index] ^= 1
		if passwordMatches(passwordPrefix+salt+"$"+hex.EncodeToString(data), password) {
			t.Fatalf("accepted incorrect digest byte %d", index)
		}
	}
	for _, invalid := range []string{
		"", stored + "$extra", stored[:len(stored)-1],
		strings.Replace(stored, "100000", "999999999", 1),
		strings.Replace(stored, salt, "z"+salt[1:], 1),
		strings.Replace(stored, digest, "z"+digest[1:], 1),
	} {
		if passwordMatches(invalid, password) {
			t.Fatal("accepted malformed password record")
		}
	}
}

// 旧账号首次登录才升级，错误密码不能改写数据库。再次登录不应重新生成盐。
func TestLegacyPasswordUpgrade(t *testing.T) {
	const old = "老密码"
	salt := strings.Repeat("ab", 32)
	legacy := fmt.Sprintf("%s$%x", salt, sha256.Sum256([]byte(salt+":"+old)))
	d := openTestDB(t, legacyDB(t, "UPDATE accounts SET password_hash='"+legacy+"';"))
	readHash := func() string {
		t.Helper()
		value, err := d.readPassword(7)
		if err != nil {
			t.Fatal(err)
		}
		return value
	}
	if _, _, err := d.Login("甲", "错误"); !errors.Is(err, ErrCredentials) || readHash() != legacy {
		t.Fatalf("wrong password modified old account: %v", err)
	}
	id, l, err := d.Login("甲", old)
	upgraded := readHash()
	if err != nil || id != 7 || l.UpdatedAt != 12345 || !strings.HasPrefix(upgraded, passwordPrefix) {
		t.Fatalf("upgrade: %d, %+v, %v", id, l, err)
	}
	if _, _, err := d.Login("甲", old); err != nil || readHash() != upgraded {
		t.Fatalf("repeated login: %v", err)
	}
	// 模拟另一台设备已读出旧摘要，此时第一个请求刚完成升级。第二个请求应核对新值，也能登录。
	if err := d.upgradePassword(id, legacy, old); err != nil || readHash() != upgraded {
		t.Fatalf("concurrent upgrade: %v", err)
	}
	if err := d.ChangePassword(id, old, "新密码"); err != nil {
		t.Fatal(err)
	}
	changed := readHash()
	if !strings.HasPrefix(changed, passwordPrefix) || !passwordMatches(changed, "新密码") ||
		strings.Split(changed, "$")[2] == strings.Split(upgraded, "$")[2] {
		t.Fatal("password change did not generate a fresh hash")
	}
	// 若另一个请求改了密码，迟到的升级既不能登录，也不能覆盖新密码。
	if err := d.upgradePassword(id, legacy, old); !errors.Is(err, ErrCredentials) || readHash() != changed {
		t.Fatalf("stale upgrade after password change: %v", err)
	}
	// 尚未登录过的旧账号也能直接走改密流程。
	if err := d.ChangePassword(19, old, "新密码"); err != nil {
		t.Fatal(err)
	}
	other, err := d.readPassword(19)
	if err != nil || !strings.HasPrefix(other, passwordPrefix) || !passwordMatches(other, "新密码") {
		t.Fatalf("change legacy password: %v", err)
	}
}
