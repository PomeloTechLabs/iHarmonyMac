// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/zip"
	"crypto/sha512"
	"encoding/hex"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"strings"
	"time"

	lru "github.com/hashicorp/golang-lru/v2"
	"golang.org/x/sync/singleflight"
)

const restoreBlock = 2 << 20

var restoreHTTP = &http.Client{Timeout: 25 * time.Second}

type restoreReader struct {
	url    *url.URL
	size   int64
	blocks *lru.Cache[int64, []byte]
	load   singleflight.Group
}

func (r *restoreReader) fetch(offset, count int64) ([]byte, int64, error) {
	location := *r.url
	query := location.Query()
	end := offset + count - 1
	rangeValue := fmt.Sprintf("%d-%d", offset, end)
	query.Set("mine-range", rangeValue)
	location.RawQuery = query.Encode()
	request, err := http.NewRequest(http.MethodGet, location.String(), nil)
	if err != nil {
		return nil, 0, err
	}
	request.Header.Set("Range", "bytes="+rangeValue)
	response, err := restoreHTTP.Do(request)
	if err != nil {
		return nil, 0, err
	}
	defer response.Body.Close()
	var start, last, total int64
	_, err = fmt.Sscanf(response.Header.Get("Content-Range"), "bytes %d-%d/%d", &start, &last, &total)
	if response.StatusCode != http.StatusPartialContent || err != nil || start != offset || last != end ||
		total <= last || (r.size != 0 && total != r.size) {
		return nil, 0, fmt.Errorf("invalid IPSW range %s: HTTP %s (%s)",
			rangeValue, response.Status, response.Header.Get("Content-Range"))
	}
	data, err := io.ReadAll(io.LimitReader(response.Body, count+1))
	if err == nil && int64(len(data)) != count {
		err = io.ErrUnexpectedEOF
	}
	return data, total, err
}

func (r *restoreReader) block(offset int64) ([]byte, error) {
	value, err, _ := r.load.Do(fmt.Sprint(offset), func() (any, error) {
		if data, ok := r.blocks.Get(offset); ok {
			return data, nil
		}
		count := min(int64(restoreBlock), r.size-offset)
		var last error
		for attempt := 0; attempt < 3; attempt++ {
			data, _, err := r.fetch(offset, count)
			if err == nil {
				r.blocks.Add(offset, data)
				return data, nil
			}
			last = err
		}
		return nil, last
	})
	if err != nil {
		return nil, err
	}
	return value.([]byte), nil
}

func (r *restoreReader) ReadAt(out []byte, offset int64) (int, error) {
	if offset < 0 {
		return 0, fmt.Errorf("negative IPSW offset %d", offset)
	}
	read := 0
	for len(out) != 0 {
		if offset >= r.size {
			return read, io.EOF
		}
		start := offset - offset%restoreBlock
		data, err := r.block(start)
		if err != nil {
			return read, err
		}
		n := copy(out, data[offset-start:])
		read += n
		offset += int64(n)
		out = out[n:]
	}
	return read, nil
}

// Read stored AEA or raw APFS members through the same reader used by local images.
func openRestoreImage(spec string) (*image, error) {
	member, reader, err := restoreMember(spec)
	if err != nil {
		return nil, err
	}
	return openStoredRestoreImage(member, reader, reader.size)
}

func openStoredRestoreImage(member *zip.File, source io.ReaderAt, size int64) (*image, error) {
	if member.Method != zip.Store {
		return nil, fmt.Errorf("%s is compressed in the IPSW and cannot be read by range", member.Name)
	}
	start, err := member.DataOffset()
	if err != nil {
		return nil, err
	}
	if start < 0 || start > size || member.UncompressedSize64 > uint64(size-start) {
		return nil, fmt.Errorf("%s extends past the IPSW", member.Name)
	}
	length := int64(member.UncompressedSize64)
	return openImageSource(member.Name, io.NewSectionReader(source, start, length), length)
}

func restoreMember(spec string) (*zip.File, *restoreReader, error) {
	location, name, ok := strings.Cut(spec, "!")
	u, err := url.Parse(location)
	if !ok || name == "" || err != nil || u.Scheme != "https" || u.Hostname() != "updates.cdn-apple.com" {
		return nil, nil, fmt.Errorf("expected an Apple restore URL followed by ! and the ZIP member name")
	}
	reader := &restoreReader{url: u}
	for attempt := 0; attempt < 3; attempt++ {
		_, reader.size, err = reader.fetch(0, 1)
		if err == nil {
			break
		}
	}
	if err != nil {
		return nil, nil, err
	}
	reader.blocks, err = lru.New[int64, []byte](32)
	if err != nil {
		return nil, nil, err
	}
	member, err := findRestoreMember(reader, reader.size, name)
	return member, reader, err
}

func findRestoreMember(source io.ReaderAt, size int64, name string) (*zip.File, error) {
	archive, err := zip.NewReader(source, size)
	if err != nil {
		return nil, err
	}
	for _, member := range archive.File {
		if member.Name == name {
			return member, nil
		}
	}
	return nil, fmt.Errorf("%s was not found in the Apple restore archive", name)
}

func openLocalRestoreImage(source *os.File, size int64, name string) (*image, error) {
	member, err := findRestoreMember(source, size, name)
	if err != nil {
		return nil, err
	}
	return openStoredRestoreImage(member, source, size)
}

// Small restore components can be ZIP-compressed. Verify the exact component
// digest from the pinned BuildManifest before publishing a local copy.
func restoreMetadataCmd(args []string) error {
	if len(args) != 3 {
		return fmt.Errorf("usage: fwprep restore-metadata IPSW!MEMBER SHA384 OUTPUT")
	}
	expected, err := hex.DecodeString(args[1])
	if err != nil || len(expected) != sha512.Size384 {
		return fmt.Errorf("expected a 48-byte SHA-384 digest")
	}
	member, _, err := restoreMember(args[0])
	if err != nil {
		return err
	}
	const limit = 128 << 20
	if member.UncompressedSize64 > limit {
		return fmt.Errorf("%s is too large for the metadata importer", member.Name)
	}
	input, err := member.Open()
	if err != nil {
		return err
	}
	defer input.Close()
	output := args[2]
	temporary := output + ".partial"
	file, err := os.OpenFile(temporary, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
	if err != nil {
		return err
	}
	defer os.Remove(temporary)
	hash := sha512.New384()
	n, copyErr := io.Copy(io.MultiWriter(file, hash), io.LimitReader(input, limit+1))
	closeErr := file.Close()
	if copyErr != nil {
		return copyErr
	}
	if closeErr != nil {
		return closeErr
	}
	actual := hex.EncodeToString(hash.Sum(nil))
	if uint64(n) != member.UncompressedSize64 || actual != hex.EncodeToString(expected) {
		return fmt.Errorf("%s differs from the expected size or SHA-384", member.Name)
	}
	if err := os.Rename(temporary, output); err != nil {
		return err
	}
	fmt.Printf("verified %s, %d bytes, SHA-384 %s\n", member.Name, n, actual)
	return nil
}
