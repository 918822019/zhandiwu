package db

import (
	"crypto/subtle"
	"errors"
	"fmt"
	"strings"
	"time"
)

// Login 先读取账号。已注册的玩家通常只需一次查询和一次密码计算，完全不占用写事务。
// SQLite 只在查库和写库时加锁，耗时的密码计算不会挡住战报、配装等请求。
func (d *DB) Login(username, password string) (int64, Loadout, error) {
	const lookup = `
SELECT user_id, password_hash, primary_weapon_id, gadget_id, perk_flags, updated_at
FROM accounts JOIN loadouts USING(user_id) WHERE username=?`
	rows, err := d.query(lookup, username)
	if err != nil {
		return 0, Loadout{}, fmt.Errorf("read account and loadout: %w", err)
	}
	var candidate string
	if len(rows) == 0 {
		candidate, err = newPasswordHash(password)
		if err != nil {
			return 0, Loadout{}, err
		}
		if err := d.initializeAccount(username, candidate); err != nil {
			return 0, Loadout{}, err
		}
		// 可能有另一个请求抢先注册了这个名字，以真正写入的记录为准。
		rows, err = d.query(lookup, username)
		if err != nil {
			return 0, Loadout{}, fmt.Errorf("read registered account: %w", err)
		}
		if len(rows) != 1 {
			return 0, Loadout{}, errors.New("account not found after registration")
		}
	}

	account := rows[0]
	id := account["user_id"].(int64)
	stored := account["password_hash"].(string)
	// 新建成功时数据库已经保存了刚算好的完整摘要。只有完全相同，才能省掉第二轮验证。
	created := candidate != "" && subtle.ConstantTimeCompare([]byte(candidate), []byte(stored)) == 1
	if !created && !passwordMatches(stored, password) {
		return 0, Loadout{}, ErrCredentials
	}
	if !strings.HasPrefix(stored, passwordPrefix) {
		if err := d.upgradePassword(id, stored, password); err != nil {
			return 0, Loadout{}, err
		}
	}
	return id, loadoutFromRow(account), nil
}

// 建号和初始配装必须一起提交。旧库如果只缺配装，INSERT OR IGNORE 会保留原密码并补齐配装。
func (d *DB) initializeAccount(username, hash string) error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.b == nil {
		return errClosed
	}
	now := time.Now().Unix()
	err := d.b.batch([]statement{
		{"INSERT OR IGNORE INTO accounts(username,password_hash,created_at) VALUES(?,?,?)", []any{username, hash, now}},
		{`INSERT OR IGNORE INTO loadouts(user_id,primary_weapon_id,gadget_id,perk_flags,updated_at)
		  SELECT user_id,0,0,0,? FROM accounts WHERE username=?`, []any{now, username}},
	})
	if err != nil {
		return fmt.Errorf("initialize account and loadout: %w", err)
	}
	return nil
}

// 只有旧密码已验证成功才会走到这里。更新条件包含旧摘要，防止覆盖刚刚修改的密码。
func (d *DB) upgradePassword(id int64, stored, password string) error {
	err := d.replacePassword(id, stored, password)
	if !errors.Is(err, ErrCredentials) {
		return err
	}
	// 两个设备同时首次登录时，只会有一个完成升级。另一个必须重新核对赢家写入的密码。
	latest, err := d.readPassword(id)
	if err != nil {
		return err
	}
	if !strings.HasPrefix(latest, passwordPrefix) || !passwordMatches(latest, password) {
		return ErrCredentials
	}
	return nil
}

// Account 只列出可以交给客户端的账号资料，避免把密码摘要和登录凭据带进响应。
type Account struct {
	UserID    int64  `json:"user_id"`
	Username  string `json:"username"`
	CreatedAt int64  `json:"created_at"`
}

func (d *DB) Account(userID int64) (Account, error) {
	rows, err := d.query("SELECT username, created_at FROM accounts WHERE user_id=?", userID)
	if err != nil {
		return Account{}, fmt.Errorf("read account: %w", err)
	}
	if len(rows) == 0 {
		return Account{}, ErrNotFound
	}
	return Account{
		UserID: userID, Username: rows[0]["username"].(string), CreatedAt: rows[0]["created_at"].(int64),
	}, nil
}

// 改密先核对旧密码，再用新的随机盐生成摘要。这里只操作已有账号，不能像首次登录那样自动建号。
func (d *DB) ChangePassword(userID int64, oldPassword, newPassword string) error {
	if oldPassword == "" || newPassword == "" || len(oldPassword) > 1024 || len(newPassword) > 1024 {
		return ErrCredentials
	}
	stored, err := d.readPassword(userID)
	if err != nil {
		return err
	}
	if !passwordMatches(stored, oldPassword) {
		return ErrCredentials
	}
	return d.replacePassword(userID, stored, newPassword)
}

func (d *DB) readPassword(userID int64) (string, error) {
	rows, err := d.query("SELECT password_hash FROM accounts WHERE user_id=?", userID)
	if err != nil {
		return "", fmt.Errorf("read password hash: %w", err)
	}
	if len(rows) == 0 {
		return "", ErrCredentials
	}
	return rows[0]["password_hash"].(string), nil
}

// 升级与改密共用同一条写入路径，先计算新摘要，再短暂占用数据库连接。
func (d *DB) replacePassword(userID int64, stored, newPassword string) error {
	hash, err := newPasswordHash(newPassword)
	if err != nil {
		return err
	}

	d.mu.Lock()
	defer d.mu.Unlock()
	if d.b == nil {
		return errClosed
	}
	// 两个请求可能同时验证了旧密码。把旧摘要也放入更新条件，保证只有第一个请求能修改成功。
	n, err := d.b.update("UPDATE accounts SET password_hash=? WHERE user_id=? AND password_hash=?", hash, userID, stored)
	if err != nil {
		return fmt.Errorf("change password: %w", err)
	}
	if n == 0 {
		return ErrCredentials
	}
	return nil
}
