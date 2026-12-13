package db

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"hash"
	"strconv"
	"strings"
)

const (
	passwordIterations = 100_000
	passwordSaltBytes  = 16
	passwordAlgorithm  = "pbkdf2_sha256$"
)

// 只接受服务支持的轮数。损坏的记录即使写着数十亿轮，也不能让登录请求一直计算。
var passwordPrefix = passwordAlgorithm + strconv.Itoa(passwordIterations) + "$"

// PBKDF2（RFC 2898）按块生成密钥。业务固定用 SHA-256，测试还会代入 RFC 6070 的 SHA-1。
// 轮数和输出长度都由调用方给出固定正数，不从请求或数据库直接读取。
func pbkdf2Key(newHash func() hash.Hash, password, salt []byte, iterations, length int) []byte {
	mac := hmac.New(newHash, password)
	size := mac.Size()
	blocks := (length + size - 1) / size
	key := make([]byte, blocks*size)
	u := make([]byte, size)
	var counter [4]byte
	for i := 0; i < blocks; i++ {
		// 第一次把盐和从 1 开始的块号一起送给 HMAC。块号占四字节，高位写在前面。
		binary.BigEndian.PutUint32(counter[:], uint32(i+1))
		mac.Reset()
		mac.Write(salt)
		mac.Write(counter[:])
		u = mac.Sum(u[:0])
		block := key[i*size : (i+1)*size]
		copy(block, u)

		// 以后每轮用上一轮的输出作输入，再逐字节异或到结果。复用 u，避免分配十万个切片。
		for j := 1; j < iterations; j++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(u[:0])
			for k := range block {
				block[k] ^= u[k]
			}
		}
	}
	return key[:length]
}

// 每次建号、改密和升级旧密码都换一份随机盐。先用原始字节计算，存入文字列时才转十六进制。
func newPasswordHash(password string) (string, error) {
	var salt [passwordSaltBytes]byte
	if _, err := rand.Read(salt[:]); err != nil {
		return "", fmt.Errorf("generate password salt: %w", err)
	}
	key := pbkdf2Key(sha256.New, []byte(password), salt[:], passwordIterations, sha256.Size)
	return passwordPrefix + hex.EncodeToString(salt[:]) + "$" + hex.EncodeToString(key), nil
}

// 格式、盐和长度可以公开检查。两种格式最终都比较完整的 32 字节摘要，首字节不同时也要比完。
func passwordMatches(stored, password string) bool {
	rest, modern := strings.CutPrefix(stored, passwordPrefix)
	if !modern {
		if strings.HasPrefix(stored, passwordAlgorithm) {
			return false
		}
		rest = stored
	}
	saltText, digest, ok := strings.Cut(rest, "$")
	if !ok || saltText == "" || len(digest) != 2*sha256.Size {
		return false
	}
	want, err := hex.DecodeString(digest)
	if err != nil {
		return false
	}
	if !modern {
		// 旧版用盐的文字形式拼接冒号和密码，只在读旧记录时保留这条分支。
		sum := sha256.Sum256([]byte(saltText + ":" + password))
		return subtle.ConstantTimeCompare(sum[:], want) == 1
	}
	if len(saltText) != 2*passwordSaltBytes {
		return false
	}
	salt, err := hex.DecodeString(saltText)
	if err != nil {
		return false
	}
	got := pbkdf2Key(sha256.New, []byte(password), salt, passwordIterations, sha256.Size)
	return subtle.ConstantTimeCompare(got, want) == 1
}
